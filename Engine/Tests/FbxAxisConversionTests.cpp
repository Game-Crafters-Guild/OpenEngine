// Locks ModelImport axis conversion so clip keys and bind/IBM data cannot
// drift onto different target bases. Pins FBX (ufbx Make), glTF identity,
// Blend Y/Z swap, FormatFromPath, and LoadFBX/LoadGLTF bake on vertices.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "EngineLogCapture.h"
#include "BlendAxisConversion.h"
#include "FbxAxisConversion.h"
#include "FbxTestFiles.h"
#include "GltfAxisConversion.h"
#include "Mathematics/Vector3.h"
#include "MeshWindingSummary.h"
#include "ModelAxisConversion.h"
#include "ModelAssetFbxTestAccess.h"
#include "PosedSkinPositions.h"
#include "StagedTestPaths.h"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>
#include <ufbx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using GameEngine::Animation::AnimChannel;
using GameEngine::Animation::AnimationClip;
using GameEngine::Animation::AnimKeyframe;
using GameEngine::Animation::AnimPath;
using GameEngine::FbxImport::Make;
using GameEngine::FbxLoaderOptions;
using GameEngine::ModelImport::ApplyEngineMirrors;
using GameEngine::ModelImport::AxisConversion;
using GameEngine::ModelImport::AxisOptions;
using GameEngine::ModelImport::ComposeEngineEulerDegrees;
using GameEngine::ModelImport::ConvertQuat;
using GameEngine::ModelImport::ConvertQuatComponents;
using GameEngine::ModelImport::ConvertVec3;
using GameEngine::ModelImport::MakeEngineConversion;
using GameEngine::ModelImport::Quat;
using GameEngine::ModelImport::Vec3;
using GameEngine::GUID;
using GameEngine::ModelAsset;
using GameEngine::ModelAssetFbxTestAccess;
using GameEngine::ModelFormat;
using GameEngine::Vector;
using GameEngine::uint8;

TEST(FbxAxisConversion, DefaultInitIsIdentity)
{
    const AxisConversion c{};
    EXPECT_FLOAT_EQ(c.m[0][0], 1.0f);
    EXPECT_FLOAT_EQ(c.m[1][1], 1.0f);
    EXPECT_FLOAT_EQ(c.m[2][2], 1.0f);
    EXPECT_FALSE(c.reverseWinding);
}

TEST(FbxAxisConversion, YupPlusZFrontIsIdentityBeforeMirrors)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    const AxisConversion c = Make(axes);
    EXPECT_FLOAT_EQ(c.m[0][0], 1.0f);
    EXPECT_FLOAT_EQ(c.m[0][1], 0.0f);
    EXPECT_FLOAT_EQ(c.m[0][2], 0.0f);
    EXPECT_FLOAT_EQ(c.m[1][0], 0.0f);
    EXPECT_FLOAT_EQ(c.m[1][1], 1.0f);
    EXPECT_FLOAT_EQ(c.m[1][2], 0.0f);
    EXPECT_FLOAT_EQ(c.m[2][0], 0.0f);
    EXPECT_FLOAT_EQ(c.m[2][1], 0.0f);
    EXPECT_FLOAT_EQ(c.m[2][2], 1.0f);
    EXPECT_FALSE(c.reverseWinding);
}

TEST(FbxAxisConversion, DefaultMirrorXMatchesLegacyUnityBake)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    AxisConversion c = Make(axes);
    ApplyEngineMirrors(c, true, false, false);
    EXPECT_FLOAT_EQ(c.m[0][0], -1.0f);
    EXPECT_FLOAT_EQ(c.m[1][1], 1.0f);
    EXPECT_FLOAT_EQ(c.m[2][2], 1.0f);
    EXPECT_TRUE(c.reverseWinding);
}

TEST(FbxAxisConversion, DoesNotNegateFrontOnYupPlusZ)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    const AxisConversion c = Make(axes);
    const ufbx_vec3 front = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, c, 1.0f);
    EXPECT_NEAR(front.x, 0.0, 1e-6);
    EXPECT_NEAR(front.y, 0.0, 1e-6);
    EXPECT_NEAR(front.z, 1.0, 1e-6);
}

TEST(FbxAxisConversion, Bake180YTurnsFrontToMinusZ)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    AxisConversion c = Make(axes);
    ComposeEngineEulerDegrees(c, 0.0f, 180.0f, 0.0f);
    const ufbx_vec3 front = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, c, 1.0f);
    EXPECT_NEAR(front.x, 0.0, 1e-5);
    EXPECT_NEAR(front.y, 0.0, 1e-5);
    EXPECT_NEAR(front.z, -1.0, 1e-5);
}

// The component map of a quaternion gives the rotation ConvertQuat gives, keeps w and the sign, and is linear, so
// a cubic key's tangents convert with its value. Each conversion here is a mirror, a bake or both.
TEST(FbxAxisConversion, AQuaternionsComponentMapIsItsRotationWithTheSignKept)
{
    std::vector<AxisConversion> conversions(4);
    ApplyEngineMirrors(conversions[0], true, false, false);
    ApplyEngineMirrors(conversions[1], true, false, false);
    ComposeEngineEulerDegrees(conversions[1], 0.0f, 90.0f, 0.0f);
    ApplyEngineMirrors(conversions[2], false, false, true);
    ComposeEngineEulerDegrees(conversions[2], 90.0f, 0.0f, 0.0f);
    ComposeEngineEulerDegrees(conversions[3], 30.0f, 45.0f, 60.0f);
    const Quat rotations[] = {{0.0f, 0.6f, 0.0f, -0.8f}, {0.5f, -0.5f, 0.5f, 0.5f}, {0.36f, 0.48f, -0.64f, -0.48f}};
    for (size_t index = 0; index < conversions.size(); ++index)
    {
        const AxisConversion& c = conversions[index];
        for (const Quat& q : rotations)
        {
            const Quat linear = ConvertQuatComponents(q, c);
            const Quat matrix = ConvertQuat(q, c);
            const float dot = linear.x * matrix.x + linear.y * matrix.y + linear.z * matrix.z + linear.w * matrix.w;
            EXPECT_NEAR(std::abs(dot), 1.0f, 1e-5f) << "conversion " << index;
            EXPECT_EQ(linear.w, q.w) << "conversion " << index;
        }
        const Quat sum = ConvertQuatComponents({0.5f, 1.1f, -0.6f, -0.32f}, c);
        const Quat a = ConvertQuatComponents(rotations[0], c);
        const Quat b = ConvertQuatComponents({0.5f, 0.5f, -0.6f, 0.48f}, c);
        EXPECT_NEAR(sum.x, a.x + b.x, 1e-5f) << "conversion " << index;
        EXPECT_NEAR(sum.y, a.y + b.y, 1e-5f) << "conversion " << index;
        EXPECT_NEAR(sum.z, a.z + b.z, 1e-5f) << "conversion " << index;
    }
}

TEST(FbxAxisConversion, BakeIdentityLeavesFront)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    AxisConversion c = Make(axes);
    ComposeEngineEulerDegrees(c, 0.0f, 0.0f, 0.0f);
    const ufbx_vec3 front = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, c, 1.0f);
    EXPECT_NEAR(front.x, 0.0, 1e-6);
    EXPECT_NEAR(front.y, 0.0, 1e-6);
    EXPECT_NEAR(front.z, 1.0, 1e-6);
}

TEST(FbxAxisConversion, ZupMayaMapsUpToEngineY)
{
    // Maya Z-up: +X right, +Z up, -Y front (or +Y; either must lift +Z to +Y).
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Z;
    axes.front = UFBX_COORDINATE_AXIS_NEGATIVE_Y;

    const AxisConversion c = Make(axes);
    const ufbx_vec3 up = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, c, 1.0f);
    EXPECT_NEAR(up.x, 0.0, 1e-6);
    EXPECT_NEAR(up.y, 1.0, 1e-6);
    EXPECT_NEAR(up.z, 0.0, 1e-6);
}

namespace
{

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

std::filesystem::path MayaLodAsciiFixture()
{
    return GameEngine::TestPaths::StagedRoot() / "Engine/Tests/Fixtures/maya_lod_group_7500_ascii.fbx";
}

// Struct default: Unity X-on, bake off. Not an identity mapping.
FbxLoaderOptions DefaultFbxOptions()
{
    return {};
}

bool LoadFixture(const Vector<uint8>& bytes, const FbxLoaderOptions& options, ModelAsset& out)
{
    return ModelAssetFbxTestAccess::Load(out, bytes, options);
}

// A store-licensed FBX from the optional, gitignored Assets/Models/FBXTest/ payload
// (staged by StageTestAssets); empty when this machine has no copy.
std::filesystem::path LicensedFbx(const char* fileName)
{
    const auto p = GameEngine::TestPaths::StagedRoot() / "Assets/Models/FBXTest" / fileName;
    std::error_code ec;
    if (std::filesystem::exists(p, ec) && !ec)
        return p;
    return {};
}

// Y-up +Z-front Null whose Lcl Translation is keyed (0,0,0) -> (10,0,100).
// In-tree so the clip pin does not depend on the licensed FBX payload or StageTestAssets.
Vector<uint8> IsolatedPlusZTranslateAscii()
{
    static const char kAscii[] = R"(; FBX 7.5.0 project file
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
		P: "TimeSpanStart", "KTime", "Time", "",0
		P: "TimeSpanStop", "KTime", "Time", "",46186158000
	}
}
Documents:  {
	Count: 1
	Document: 1000, "", "Scene" {
		Properties70:  {
			P: "SourceObject", "object", "", ""
			P: "ActiveAnimStackName", "KString", "", "", "Take"
		}
		RootNode: 0
	}
}
Definitions:  {
	Version: 100
	Count: 6
	ObjectType: "GlobalSettings" { Count: 1 }
	ObjectType: "Model" { Count: 1 }
	ObjectType: "NodeAttribute" { Count: 1 }
	ObjectType: "AnimationStack" { Count: 1 }
	ObjectType: "AnimationLayer" { Count: 1 }
	ObjectType: "AnimationCurveNode" { Count: 1 }
	ObjectType: "AnimationCurve" { Count: 2 }
}
Objects:  {
	NodeAttribute: 2001, "NodeAttribute::", "Null" {
	}
	Model: 2000, "Model::Mover", "Null" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0,0
			P: "Lcl Rotation", "Lcl Rotation", "", "A",0,0,0
			P: "Lcl Scaling", "Lcl Scaling", "", "A",1,1,1
			P: "DefaultAttributeIndex", "int", "Integer", "",0
		}
		Shading: Y
		Culling: "CullingOff"
	}
	AnimationStack: 3000, "AnimStack::Take", "" {
		Properties70:  {
			P: "LocalStart", "KTime", "Time", "",0
			P: "LocalStop", "KTime", "Time", "",46186158000
			P: "ReferenceStart", "KTime", "Time", "",0
			P: "ReferenceStop", "KTime", "Time", "",46186158000
		}
	}
	AnimationLayer: 3001, "AnimLayer::BaseLayer", "" {
	}
	AnimationCurveNode: 4000, "AnimCurveNode::T", "T" {
		Properties70:  {
			P: "d|X", "Number", "", "A",0
			P: "d|Y", "Number", "", "A",0
			P: "d|Z", "Number", "", "A",0
		}
	}
	AnimationCurve: 5000, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,100 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
	AnimationCurve: 5001, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *2 { a: 0,46186158000 }
		KeyValueFloat: *2 { a: 0,10 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 2 }
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",2001,2000
	C: "OO",3001,3000
	C: "OO",4000,3001
	C: "OP",4000,2000, "Lcl Translation"
	C: "OP",5001,4000, "d|X"
	C: "OP",5000,4000, "d|Z"
}
Takes:  {
	Current: "Take"
	Take: "Take" {
		FileName: "Take.tak"
		LocalTime: 0,46186158000
		ReferenceTime: 0,46186158000
	}
}
)";
    Vector<uint8> bytes(sizeof(kAscii) - 1u);
    std::memcpy(bytes.data(), kAscii, bytes.size());
    return bytes;
}

// A triangle skinned to the limb node Hips by one cluster. Spine is a limb node under Hips that no cluster names, and
// Hand_Socket is a null under Spine.
Vector<uint8> OneClusterSkinAscii()
{
    static const char kAscii[] = R"(; FBX 7.5.0 project file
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
		P: "UnitScaleFactor", "double", "Number", "",100
	}
}
Objects:  {
	Geometry: 1000, "Geometry::Body", "Mesh" {
		Vertices: *9 {
			a: 0,0,0,1,0,0,0,1,0
		}
		PolygonVertexIndex: *3 {
			a: 0,1,-3
		}
		GeometryVersion: 124
	}
	Model: 2000, "Model::Body", "Mesh" {
		Version: 232
	}
	NodeAttribute: 3001, "NodeAttribute::Hips", "LimbNode" {
		TypeFlags: "Skeleton"
	}
	Model: 3000, "Model::Hips", "LimbNode" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,1,0
		}
	}
	NodeAttribute: 4001, "NodeAttribute::Spine", "LimbNode" {
		TypeFlags: "Skeleton"
	}
	Model: 4000, "Model::Spine", "LimbNode" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0,0.5,0
		}
	}
	NodeAttribute: 5001, "NodeAttribute::", "Null" {
	}
	Model: 5000, "Model::Hand_Socket", "Null" {
		Version: 232
		Properties70:  {
			P: "Lcl Translation", "Lcl Translation", "", "A",0.2,0,0
		}
	}
	Deformer: 6000, "Deformer::", "Skin" {
		Version: 101
		Link_DeformAcuracy: 50
	}
	Deformer: 7000, "SubDeformer::", "Cluster" {
		Version: 100
		Indexes: *3 {
			a: 0,1,2
		}
		Weights: *3 {
			a: 1,1,1
		}
		Transform: *16 {
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,-1,0,1
		}
		TransformLink: *16 {
			a: 1,0,0,0,0,1,0,0,0,0,1,0,0,1,0,1
		}
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",1000,2000
	C: "OO",3000,0
	C: "OO",3001,3000
	C: "OO",4000,3000
	C: "OO",4001,4000
	C: "OO",5000,4000
	C: "OO",5001,5000
	C: "OO",6000,1000
	C: "OO",7000,6000
	C: "OO",3000,7000
}
)";
    Vector<uint8> bytes(sizeof(kAscii) - 1u);
    std::memcpy(bytes.data(), kAscii, bytes.size());
    return bytes;
}

// Bake opts must match AnimationClip.cpp (ufbx bake then ConvertVec3).
ufbx_baked_anim* BakeFirstStack(ufbx_scene* scene, ufbx_error* err)
{
    if (!scene || scene->anim_stacks.count == 0)
        return nullptr;
    const ufbx_anim* anim = scene->anim_stacks.data[0]->anim;
    const double fileFps = scene->settings.frames_per_second > 0.0
        ? scene->settings.frames_per_second
        : 30.0;
    const double sampleHz = std::max(fileFps, 30.0);
    ufbx_bake_opts bakeOpts{};
    bakeOpts.trim_start_time = true;
    bakeOpts.resample_rate = sampleHz;
    bakeOpts.minimum_sample_rate = sampleHz;
    bakeOpts.step_handling = UFBX_BAKE_STEP_HANDLING_DEFAULT;
    bakeOpts.key_reduction_enabled = true;
    bakeOpts.key_reduction_rotation = true;
    return ufbx_bake_anim(scene, anim, &bakeOpts, err);
}

void ExpectClipKeysUseEngineConversion(const Vector<uint8>& bytes, const std::filesystem::path& path)
{
    ufbx_load_opts opts{};
    opts.ignore_geometry = true;
    opts.ignore_embedded = true;
    opts.load_external_files = false;
    opts.ignore_missing_external_files = true;
    ufbx_error err{};
    ufbx_scene* scene = ufbx_load_memory(bytes.data(), bytes.size(), &opts, &err);
    ASSERT_NE(scene, nullptr) << (err.description.length ? std::string(err.description.data, err.description.length) : path.string());
    if (scene->anim_stacks.count == 0)
    {
        ufbx_free_scene(scene);
        FAIL() << "no anim stacks: " << path.string();
        return;
    }

    const float unitScale = scene->settings.unit_meters > 0.0
        ? static_cast<float>(scene->settings.unit_meters)
        : 1.0f;
    const AxisConversion engineC = GameEngine::FbxImport::MakeEngineConversion(scene->settings.axes, FbxLoaderOptions{});
    AxisConversion legacyC = Make(scene->settings.axes);
    ApplyEngineMirrors(legacyC, true, false, true);

    ufbx_error bakeErr{};
    ufbx_baked_anim* baked = BakeFirstStack(scene, &bakeErr);
    if (!baked)
    {
        ufbx_free_scene(scene);
        FAIL() << "ufbx bake failed: " << path.string();
        return;
    }

    AnimationClip clip(GUID::Generate(), path);
    ASSERT_TRUE(clip.LoadFromData(bytes)) << path.string();
    ASSERT_FALSE(clip.GetChannels().empty()) << path.string();

    int compared = 0;
    int disagreedLegacy = 0;
    for (const ufbx_baked_node& bakedNode : baked->nodes)
    {
        for (const ufbx_baked_vec3& tk : bakedNode.translation_keys)
        {
            if (std::fabs(tk.value.z) < 1.0e-3)
                continue;
            const ufbx_vec3 engineT = GameEngine::FbxImport::ConvertVec3(tk.value, engineC, unitScale);
            const ufbx_vec3 legacyT = GameEngine::FbxImport::ConvertVec3(tk.value, legacyC, unitScale);
            if (std::fabs(engineT.z - legacyT.z) < 1.0e-3)
                continue;

            const AnimChannel* chan = nullptr;
            for (const AnimChannel& ch : clip.GetChannels())
            {
                if (ch.path == AnimPath::Translation && ch.boneIndex == bakedNode.typed_id)
                {
                    chan = &ch;
                    break;
                }
            }
            if (!chan)
                continue;
            for (const auto& key : chan->keys)
            {
                if (std::fabs(key.time - static_cast<float>(tk.time)) > 1.0e-3f)
                    continue;
                EXPECT_NEAR(key.translation[0], engineT.x, 1.0e-3) << path.string();
                EXPECT_NEAR(key.translation[1], engineT.y, 1.0e-3) << path.string();
                EXPECT_NEAR(key.translation[2], engineT.z, 1.0e-3) << path.string();
                if (std::fabs(key.translation[2] - static_cast<float>(legacyT.z)) > 1.0e-3f)
                    ++disagreedLegacy;
                ++compared;
                break;
            }
        }
    }

    ufbx_free_baked_anim(baked);
    ufbx_free_scene(scene);

    ASSERT_GT(compared, 0) << "no Z-discriminating translation keys in " << path.string();
    EXPECT_GT(disagreedLegacy, 0) << "clip keys still match legacy -Z front in " << path.string();
}

} // namespace

// FBX materials have no vertex-colour input: every material the loader imports
// ignores the mesh's colour layer, which glTF materials multiply in by spec.
TEST(FbxMaterialImport, MaterialsIgnoreVertexColor)
{
    const std::filesystem::path fixture = MayaLodAsciiFixture();
    if (!std::filesystem::exists(fixture))
        GTEST_SKIP() << "fixture missing: " << fixture.string();

    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(fixture, bytes));
    ModelAsset model(GUID::Generate(), fixture);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), model));
    ASSERT_FALSE(model.GetMaterials().empty());
    for (const auto& material : model.GetMaterials())
        EXPECT_TRUE(material.IgnoresVertexColor) << material.Name;
}

TEST(FbxAxisConversion, LoadFbxBake180YMirrorsXAndZ)
{
    // Engine-space 180 Y after the X-reflect conversion maps (x,y,z) -> (-x,y,-z).
    // This is the loader path the inspector bake toggles actually run, not the
    // 3x3 helper alone.
    const std::filesystem::path fixture = MayaLodAsciiFixture();
    if (!std::filesystem::exists(fixture))
        GTEST_SKIP() << "fixture missing: " << fixture.string();

    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(fixture, bytes));

    ModelAsset plain(GUID::Generate(), fixture);
    ModelAsset baked(GUID::Generate(), fixture);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), plain));

    FbxLoaderOptions bakeY = DefaultFbxOptions();
    bakeY.Axis.BakeRotationDeg[1] = 180.0f;
    bakeY.Axis.BakeRotationAxisEnabled[1] = true;
    ASSERT_TRUE(LoadFixture(bytes, bakeY, baked));

    ASSERT_EQ(plain.GetMeshCount(), baked.GetMeshCount());
    ASSERT_GT(plain.GetMeshCount(), 0u);

    float maxXZ = 0.0f;
    size_t compared = 0;
    for (GameEngine::uint32 i = 0; i < plain.GetMeshCount(); ++i)
    {
        const auto& aMesh = plain.GetMesh(i);
        const auto& bMesh = baked.GetMesh(i);
        ASSERT_EQ(aMesh.Vertices.size(), bMesh.Vertices.size()) << aMesh.Name;
        for (size_t v = 0; v < aMesh.Vertices.size(); ++v)
        {
            const float* a = aMesh.Vertices[v].Position;
            const float* b = bMesh.Vertices[v].Position;
            EXPECT_NEAR(b[0], -a[0], 1e-4f) << aMesh.Name << " v" << v;
            EXPECT_NEAR(b[1], a[1], 1e-4f) << aMesh.Name << " v" << v;
            EXPECT_NEAR(b[2], -a[2], 1e-4f) << aMesh.Name << " v" << v;
            maxXZ = std::max(maxXZ, std::max(std::fabs(a[0]), std::fabs(a[2])));
            ++compared;
        }
    }
    EXPECT_GT(compared, 0u);
    EXPECT_GT(maxXZ, 1e-3f) << "fixture vertices have no XZ extent; bake 180Y would be a tautology";
}

TEST(FbxAxisConversion, LoadFbxMirrorXOffNegatesXRelativeToDefault)
{
    const std::filesystem::path fixture = MayaLodAsciiFixture();
    if (!std::filesystem::exists(fixture))
        GTEST_SKIP() << "fixture missing: " << fixture.string();

    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(fixture, bytes));

    ModelAsset mirrored(GUID::Generate(), fixture);
    ModelAsset raw(GUID::Generate(), fixture);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), mirrored));

    FbxLoaderOptions noX = DefaultFbxOptions();
    noX.Axis.MirrorAxis[0] = false;
    ASSERT_TRUE(LoadFixture(bytes, noX, raw));

    ASSERT_EQ(mirrored.GetMeshCount(), raw.GetMeshCount());
    ASSERT_GT(mirrored.GetMeshCount(), 0u);
    const auto& a = mirrored.GetMesh(0).Vertices;
    const auto& b = raw.GetMesh(0).Vertices;
    ASSERT_EQ(a.size(), b.size());
    ASSERT_FALSE(a.empty());
    EXPECT_NEAR(b[0].Position[0], -a[0].Position[0], 1e-4f);
    EXPECT_NEAR(b[0].Position[1], a[0].Position[1], 1e-4f);
    EXPECT_NEAR(b[0].Position[2], a[0].Position[2], 1e-4f);
}

TEST(FbxAxisConversion, LoadFbxDisabledBakeAxisIsIdentity)
{
    const std::filesystem::path fixture = MayaLodAsciiFixture();
    if (!std::filesystem::exists(fixture))
        GTEST_SKIP() << "fixture missing: " << fixture.string();

    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(fixture, bytes));

    ModelAsset plain(GUID::Generate(), fixture);
    ModelAsset stored(GUID::Generate(), fixture);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), plain));

    FbxLoaderOptions disabledY = DefaultFbxOptions();
    disabledY.Axis.BakeRotationDeg[1] = 180.0f;
    disabledY.Axis.BakeRotationAxisEnabled[1] = false;
    ASSERT_TRUE(LoadFixture(bytes, disabledY, stored));

    ASSERT_EQ(plain.GetMeshCount(), stored.GetMeshCount());
    ASSERT_GT(plain.GetMeshCount(), 0u);
    const auto& a = plain.GetMesh(0).Vertices;
    const auto& b = stored.GetMesh(0).Vertices;
    ASSERT_EQ(a.size(), b.size());
    ASSERT_FALSE(a.empty());
    EXPECT_NEAR(b[0].Position[0], a[0].Position[0], 1e-5f);
    EXPECT_NEAR(b[0].Position[1], a[0].Position[1], 1e-5f);
    EXPECT_NEAR(b[0].Position[2], a[0].Position[2], 1e-5f);
}

TEST(FbxAxisConversion, EngineConversionKeepsPlusZFront)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    const AxisConversion c = GameEngine::FbxImport::MakeEngineConversion(axes, DefaultFbxOptions());
    const ufbx_vec3 front = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, c, 1.0f);
    EXPECT_NEAR(front.x, 0.0, 1e-6);
    EXPECT_NEAR(front.y, 0.0, 1e-6);
    EXPECT_NEAR(front.z, 1.0, 1e-6);
}

TEST(FbxAxisConversion, LegacyNegZFrontFlipsZ)
{
    ufbx_coordinate_axes axes{};
    axes.right = UFBX_COORDINATE_AXIS_POSITIVE_X;
    axes.up = UFBX_COORDINATE_AXIS_POSITIVE_Y;
    axes.front = UFBX_COORDINATE_AXIS_POSITIVE_Z;

    AxisConversion legacy = Make(axes);
    ApplyEngineMirrors(legacy, true, false, true);
    const ufbx_vec3 front = GameEngine::FbxImport::ConvertVec3({{{0.0, 0.0, 1.0}}}, legacy, 1.0f);
    EXPECT_NEAR(front.z, -1.0, 1e-6);
}

// The clips of an FBX name that FBX as their model: its GUID and its path.
TEST(FbxAxisConversion, EmbeddedClipNamesItsModel)
{
    ModelAsset model(GUID::Generate(), "Characters/plus_z_translate.fbx");
    ASSERT_TRUE(LoadFixture(IsolatedPlusZTranslateAscii(), FbxLoaderOptions{}, model));
    auto& clips = GameEngine::Engine::Renderer::ClipStore::Instance();
    const auto clip = clips.Get(clips.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(model.GetGUID(), 0)));
    ASSERT_TRUE(clip);
    EXPECT_EQ(clip->GetSourceModel().guid, model.GetGUID());
    EXPECT_EQ(clip->GetSourceModel().path, "Characters/plus_z_translate.fbx");
}

// The root node that the reader adds to every scene has a key, and the import does not ask the file to name it.
TEST(FbxAxisConversion, TheReadersOwnRootStaysOutOfTheKeyLine)
{
    ModelAsset model(GUID::Generate(), "plus_z_translate.fbx");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("FbxAxisConversionTests sink is live");
        loaded = LoadFixture(IsolatedPlusZTranslateAscii(), FbxLoaderOptions{}, model);
        Logger::Log::Flush();
    }
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_TRUE(loaded);
    const auto* skeleton = GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(model.GetSkeletonId());
    ASSERT_NE(skeleton, nullptr);
    EXPECT_NE(skeleton->FindBoneByKey("Mover"), UINT32_MAX);
    ASSERT_LT(skeleton->ImporterRootBone, skeleton->BoneCount);
    EXPECT_EQ(skeleton->FindBoneByKey(skeleton->BoneKeys.at(skeleton->ImporterRootBone)), skeleton->ImporterRootBone)
        << "the reader's root keeps a key";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "no unique name"), 0u);
}

// The skeleton of a skinned FBX marks the bones that a skin cluster binds, and no other node: the limb node that no
// cluster names, the null and the mesh node stay unmarked.
TEST(FbxSkinClusterImport, TheSkeletonMarksTheBonesThatASkinClusterBinds)
{
    ModelAsset model(GUID::Generate(), "one_cluster_skin.fbx");
    ASSERT_TRUE(LoadFixture(OneClusterSkinAscii(), DefaultFbxOptions(), model));
    const auto* skeleton = GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(model.GetSkeletonId());
    ASSERT_NE(skeleton, nullptr);
    ASSERT_EQ(skeleton->BoneNames.size(), skeleton->BoneCount);
    for (const char* name : {"Hips", "Spine", "Hand_Socket", "Body"})
        ASSERT_NE(std::find(skeleton->BoneNames.begin(), skeleton->BoneNames.end(), name), skeleton->BoneNames.end())
            << "premise: the node " << name << " is a bone";
    ASSERT_EQ(skeleton->SkinBoundBones.size(), skeleton->BoneCount);
    for (GameEngine::uint32 bone = 0; bone < skeleton->BoneCount; ++bone)
        EXPECT_EQ(skeleton->SkinBoundBones[bone] != 0, skeleton->BoneNames[bone] == "Hips") << skeleton->BoneNames[bone];
}

namespace
{

// Appends the triangle `name` (geometry `id`, model id + 1000, skin id + 5000, cluster id + 6000), skinned to Hips
// (model 3000) by one cluster whose Transform is `transform` (16 numbers, column-major).
void AppendTriangleOnHips(std::string& objects, std::string& connections, int id, const std::string& name,
                          const std::string& transform)
{
    const std::string geometry = std::to_string(id);
    const std::string model = std::to_string(id + 1000);
    const std::string skin = std::to_string(id + 5000);
    const std::string cluster = std::to_string(id + 6000);
    objects += "\tGeometry: " + geometry + ", \"Geometry::" + name + "\", \"Mesh\" {\n"
               "\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n"
               "\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t\tGeometryVersion: 124\n\t}\n"
               "\tModel: " + model + ", \"Model::" + name + "\", \"Mesh\" {\n\t\tVersion: 232\n\t}\n"
               "\tDeformer: " + skin + ", \"Deformer::\", \"Skin\" {\n\t\tVersion: 101\n\t\tLink_DeformAcuracy: 50\n\t}\n"
               "\tDeformer: " + cluster + ", \"SubDeformer::\", \"Cluster\" {\n\t\tVersion: 100\n"
               "\t\tIndexes: *3 {\n\t\t\ta: 0,1,2\n\t\t}\n\t\tWeights: *3 {\n\t\t\ta: 1,1,1\n\t\t}\n"
               "\t\tTransform: *16 {\n\t\t\ta: " + transform + "\n\t\t}\n"
               "\t\tTransformLink: *16 {\n\t\t\ta: 1,0,0,0,0,1,0,0,0,0,1,0,0,1,0,1\n\t\t}\n\t}\n";
    connections += "\tC: \"OO\"," + model + ",0\n\tC: \"OO\"," + geometry + "," + model + "\n\tC: \"OO\"," + skin + "," +
                   geometry + "\n\tC: \"OO\"," + cluster + "," + skin + "\n\tC: \"OO\",3000," + cluster + "\n";
}

// Body's cluster binds the limb node Hips at rest (1 unit up). Sword's cluster maps Sword's vertices to Hips by
// `swordTransform`. Either triangle can be left out.
Vector<uint8> TrianglesOnOneBoneAscii(bool withBody, bool withSword, const std::string& swordTransform)
{
    std::string objects = "\tNodeAttribute: 3001, \"NodeAttribute::Hips\", \"LimbNode\" {\n\t\tTypeFlags: \"Skeleton\"\n\t}\n"
                          "\tModel: 3000, \"Model::Hips\", \"LimbNode\" {\n\t\tVersion: 232\n\t\tProperties70:  {\n"
                          "\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",0,1,0\n\t\t}\n\t}\n";
    std::string connections = "\tC: \"OO\",3000,0\n\tC: \"OO\",3001,3000\n";
    if (withBody)
        AppendTriangleOnHips(objects, connections, 1000, "Body", "1,0,0,0,0,1,0,0,0,0,1,0,0,-1,0,1");
    if (withSword)
        AppendTriangleOnHips(objects, connections, 1100, "Sword", swordTransform);
    const std::string ascii = "; FBX 7.5.0 project file\nFBXHeaderExtension:  {\n\tFBXHeaderVersion: 1003\n"
                              "\tFBXVersion: 7500\n}\nGlobalSettings:  {\n\tVersion: 1000\n\tProperties70:  {\n"
                              "\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\",1\n\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n"
                              "\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\",2\n\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\",1\n"
                              "\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n"
                              "\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",100\n\t}\n}\nObjects:  {\n" +
                              objects + "}\nConnections:  {\n" + connections + "}\n";
    return Vector<uint8>(ascii.begin(), ascii.end());
}

// Sword's vertices sit 2 units along +X from Body's in the bind: one rigid move from Body's bind of Hips.
const std::string kSwordTwoUnitsAlongX = "1,0,0,0,0,1,0,0,0,0,1,0,2,-1,0,1";
// Sword's bind stretches Hips' Y axis two-fold: no rigid move explains it.
const std::string kSwordStretchedAlongY = "1,0,0,0,0,2,0,0,0,0,1,0,0,-1,0,1";

struct SkinnedFbx
{
    std::unique_ptr<ModelAsset> Asset;
    std::vector<std::string> Lines;
    const GameEngine::Animation::SkeletonData* Skeleton = nullptr;
};

SkinnedFbx LoadSkinnedFbx(const Vector<uint8>& bytes)
{
    SkinnedFbx file;
    file.Asset = std::make_unique<ModelAsset>(GUID::Generate(), "triangles_on_one_bone.fbx");
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&file.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("FbxAxisConversionTests sink is live");
        EXPECT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), *file.Asset));
        Logger::Log::Flush();
    }
    file.Skeleton = GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(file.Asset->GetSkeletonId());
    return file;
}

// The posed vertices of the mesh `name` of `file`, with Hips turned a quarter about engine +Z.
std::vector<glm::vec3> PosedWithHipsTurned(const SkinnedFbx& file, const std::string& name)
{
    if (!file.Skeleton)
    {
        ADD_FAILURE() << "no skeleton";
        return {};
    }
    const auto hips = std::find(file.Skeleton->BoneNames.begin(), file.Skeleton->BoneNames.end(), "Hips");
    for (GameEngine::uint32 index = 0; index < file.Asset->GetMeshCount(); ++index)
    {
        const GameEngine::Mesh& mesh = file.Asset->GetMesh(index);
        if (mesh.Name != name && mesh.SourceNodeName != name)
            continue;
        if (hips == file.Skeleton->BoneNames.end() || !mesh.IsSkinned())
        {
            ADD_FAILURE() << "premise: " << name << " is skinned to the bone Hips";
            return {};
        }
        return GameEngine::TestPoses::PosedSkinPositions(
            *file.Skeleton, mesh, static_cast<GameEngine::uint32>(hips - file.Skeleton->BoneNames.begin()),
            glm::angleAxis(glm::half_pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f)));
    }
    ADD_FAILURE() << "no mesh " << name;
    return {};
}

void ExpectSamePositions(const std::vector<glm::vec3>& actual, const std::vector<glm::vec3>& expected,
                         const std::string& what)
{
    ASSERT_EQ(actual.size(), expected.size()) << what;
    for (size_t vertex = 0; vertex < actual.size(); ++vertex)
    {
        EXPECT_NEAR(actual[vertex].x, expected[vertex].x, 1e-4f) << what << " vertex " << vertex;
        EXPECT_NEAR(actual[vertex].y, expected[vertex].y, 1e-4f) << what << " vertex " << vertex;
        EXPECT_NEAR(actual[vertex].z, expected[vertex].z, 1e-4f) << what << " vertex " << vertex;
    }
}

} // namespace

// Two meshes bind one bone one rigid move apart. Each posed vertex lands where it lands in a file of that mesh alone,
// and the moved file gets its own cooked-LOD key.
TEST(FbxSkinClusterImport, TwoMeshesBoundToOneBoneOneRigidMoveApartEachFollowItsOwnBind)
{
    const SkinnedFbx both = LoadSkinnedFbx(TrianglesOnOneBoneAscii(true, true, kSwordTwoUnitsAlongX));
    const SkinnedFbx body = LoadSkinnedFbx(TrianglesOnOneBoneAscii(true, false, kSwordTwoUnitsAlongX));
    const SkinnedFbx sword = LoadSkinnedFbx(TrianglesOnOneBoneAscii(false, true, kSwordTwoUnitsAlongX));
    const std::vector<glm::vec3> bodyAlone = PosedWithHipsTurned(body, "Body");
    const std::vector<glm::vec3> swordAlone = PosedWithHipsTurned(sword, "Sword");
    ASSERT_EQ(swordAlone.size(), 3u);
    ASSERT_GT(glm::length(swordAlone[0] - bodyAlone[0]), 1e-3f) << "premise: the two binds differ";
    ExpectSamePositions(PosedWithHipsTurned(both, "Body"), bodyAlone, "Body");
    ExpectSamePositions(PosedWithHipsTurned(both, "Sword"), swordAlone, "Sword");
    EXPECT_NE(ModelAssetFbxTestAccess::ParseOptionsHash(*both.Asset), ModelAssetFbxTestAccess::ParseOptionsHash(*body.Asset));
}

// A second mesh whose bind of the bone no rigid move explains keeps the first mesh's bind, so the first mesh stays
// right, and one warning names it.
TEST(FbxSkinClusterImport, AMeshWhoseBindNoRigidMoveExplainsKeepsTheFirstBindAndWarnsByName)
{
    const SkinnedFbx both = LoadSkinnedFbx(TrianglesOnOneBoneAscii(true, true, kSwordStretchedAlongY));
    const SkinnedFbx body = LoadSkinnedFbx(TrianglesOnOneBoneAscii(true, false, kSwordStretchedAlongY));
    ExpectSamePositions(PosedWithHipsTurned(both, "Body"), PosedWithHipsTurned(body, "Body"), "Body");
    const auto warnings = std::count_if(both.Lines.begin(), both.Lines.end(), [](const std::string& line)
                                        { return line.find("mesh 'Sword' binds its bones otherwise") != std::string::npos; });
    EXPECT_EQ(warnings, 1);
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*both.Asset), ModelAssetFbxTestAccess::ParseOptionsHash(*body.Asset));
}

TEST(FbxAxisConversion, IsolatedAsciiClipKeysKeepPlusZFront)
{
    const Vector<uint8> bytes = IsolatedPlusZTranslateAscii();
    const std::filesystem::path path{"plus_z_translate.fbx"};
    ASSERT_NO_FATAL_FAILURE(ExpectClipKeysUseEngineConversion(bytes, path));

    AnimationClip clip(GUID::Generate(), path);
    ASSERT_TRUE(clip.LoadFromData(bytes));

    const AnimChannel* trans = nullptr;
    for (const AnimChannel& ch : clip.GetChannels())
    {
        if (ch.path == AnimPath::Translation && !ch.keys.empty())
        {
            trans = &ch;
            break;
        }
    }
    ASSERT_NE(trans, nullptr);
    const AnimKeyframe& last = trans->keys.back();
    // Source end key is (+10, 0, +100). Default X-mirror keeps +Z and negates X.
    EXPECT_LT(last.translation[0], 0.0f);
    EXPECT_GT(last.translation[2], 0.0f);
}

TEST(FbxAxisConversion, ClipKeysMatchEngineConversionNotLegacyNegZ_Sheep)
{
    const auto path = LicensedFbx("Sheep.fbx");
    if (path.empty())
        GTEST_SKIP() << "Sheep.fbx not in Assets/Models/FBXTest";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();
    ASSERT_NO_FATAL_FAILURE(ExpectClipKeysUseEngineConversion(bytes, path));
}

// The written walk: a humanoid in meters whose hip strides along +Z.
TEST(FbxAxisConversion, ClipKeysMatchEngineConversionNotLegacyNegZ_WrittenWalk)
{
    const Vector<uint8> bytes = GameEngine::TestFiles::WalkingHumanoidFbx(GameEngine::TestFiles::kFbxSourceHumanoid);
    ASSERT_NO_FATAL_FAILURE(ExpectClipKeysUseEngineConversion(bytes, "walk.fbx"));
}

TEST(FbxAxisConversion, FormatFromPathClassifiesExtensions)
{
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.fbx"), ModelFormat::FBX);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.FBX"), ModelFormat::FBX);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.gltf"), ModelFormat::GLTF);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.GLB"), ModelFormat::GLB);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.blend"), ModelFormat::BLEND);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.obj"), ModelFormat::OBJ);
    EXPECT_EQ(ModelAsset::FormatFromPath("mesh.png"), ModelFormat::Unknown);
    // A name outside ASCII is read without the code page: only the extension decides.
    EXPECT_EQ(ModelAsset::FormatFromPath(std::filesystem::path(u8"mesh.ЖЖ")), ModelFormat::Unknown);
    EXPECT_EQ(ModelAsset::FormatFromPath(std::filesystem::path(u8"ЖЖ.FBX")), ModelFormat::FBX);
}

TEST(FbxAxisConversion, UsesAxisImportOptionsForFbxGltfBlendNotObj)
{
    EXPECT_TRUE(ModelAsset::UsesAxisImportOptions(ModelFormat::FBX));
    EXPECT_TRUE(ModelAsset::UsesAxisImportOptions(ModelFormat::GLTF));
    EXPECT_TRUE(ModelAsset::UsesAxisImportOptions(ModelFormat::GLB));
    EXPECT_TRUE(ModelAsset::UsesAxisImportOptions(ModelFormat::BLEND));
    EXPECT_FALSE(ModelAsset::UsesAxisImportOptions(ModelFormat::OBJ));
    EXPECT_FALSE(ModelAsset::UsesAxisImportOptions(ModelFormat::Unknown));
}

TEST(FbxAxisConversion, GltfSourceConversionIsIdentityBeforeMirrors)
{
    const AxisConversion c = GameEngine::GltfImport::SourceConversion();
    EXPECT_FLOAT_EQ(c.m[0][0], 1.0f);
    EXPECT_FLOAT_EQ(c.m[1][1], 1.0f);
    EXPECT_FLOAT_EQ(c.m[2][2], 1.0f);
    EXPECT_FALSE(c.reverseWinding);
}

TEST(FbxAxisConversion, BlendSourceConversionSwapsYZBeforeMirrors)
{
    const AxisConversion c = GameEngine::BlendImport::SourceConversion();
    const Vec3 x = ConvertVec3({1.0f, 0.0f, 0.0f}, c, 1.0f);
    const Vec3 y = ConvertVec3({0.0f, 1.0f, 0.0f}, c, 1.0f);
    const Vec3 z = ConvertVec3({0.0f, 0.0f, 1.0f}, c, 1.0f);
    EXPECT_NEAR(x.x, 1.0, 1e-6);
    EXPECT_NEAR(x.y, 0.0, 1e-6);
    EXPECT_NEAR(x.z, 0.0, 1e-6);
    EXPECT_NEAR(y.x, 0.0, 1e-6);
    EXPECT_NEAR(y.y, 0.0, 1e-6);
    EXPECT_NEAR(y.z, 1.0, 1e-6);
    EXPECT_NEAR(z.x, 0.0, 1e-6);
    EXPECT_NEAR(z.y, 1.0, 1e-6);
    EXPECT_NEAR(z.z, 0.0, 1e-6);
    EXPECT_TRUE(c.reverseWinding);
}

TEST(FbxAxisConversion, BlendDefaultMirrorsMatchLegacyBtoE)
{
    const AxisConversion c = MakeEngineConversion(
        GameEngine::BlendImport::SourceConversion(), AxisOptions{});
    const Vec3 p = ConvertVec3({1.0f, 2.0f, 3.0f}, c, 1.0f);
    EXPECT_NEAR(p.x, -1.0, 1e-6);
    EXPECT_NEAR(p.y, 3.0, 1e-6);
    EXPECT_NEAR(p.z, 2.0, 1e-6);
    EXPECT_FALSE(c.reverseWinding);
    // Engine-order quat (X,Y,Z,W). B_to_E on the vector part is (-qx, qz, qy).
    const Quat q = ConvertQuat({0.0f, 1.0f, 0.0f, 0.0f}, c);
    EXPECT_NEAR(q.x, 0.0, 1e-5);
    EXPECT_NEAR(q.y, 0.0, 1e-5);
    EXPECT_NEAR(std::fabs(q.z), 1.0, 1e-5);
    EXPECT_NEAR(q.w, 0.0, 1e-5);
}

std::filesystem::path BlendSamplePendulum()
{
    return GameEngine::TestPaths::StagedRoot()
        / "Tests/BlendSamples/anim-fund-rigs"
        / "animation_fundamental_rigs_release_01/pendulum.blend";
}

TEST(FbxAxisConversion, LoadBlendDefaultNegatesXRelativeToMirrorXOff)
{
    const auto path = BlendSamplePendulum();
    if (!std::filesystem::exists(path))
        GTEST_SKIP() << "blend-samples pendulum.blend not present";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();

    ModelAsset mirrored(GUID::Generate(), path);
    ModelAsset raw(GUID::Generate(), path);
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadBlend(mirrored, bytes, DefaultFbxOptions()));
    FbxLoaderOptions noX = DefaultFbxOptions();
    noX.Axis.MirrorAxis[0] = false;
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadBlend(raw, bytes, noX));
    ASSERT_GT(mirrored.GetMeshCount(), 0u);
    ASSERT_EQ(mirrored.GetMeshCount(), raw.GetMeshCount());
    ASSERT_GT(mirrored.GetMesh(0).Vertices.size(), 0u);
    const float* a = mirrored.GetMesh(0).Vertices[0].Position;
    const float* b = raw.GetMesh(0).Vertices[0].Position;
    EXPECT_NEAR(a[0], -b[0], 1e-4f);
    EXPECT_NEAR(a[1], b[1], 1e-4f);
    EXPECT_NEAR(a[2], b[2], 1e-4f);
    EXPECT_GT(std::fabs(b[0]) + std::fabs(b[1]) + std::fabs(b[2]), 1e-4f)
        << "pendulum v0 has no extent; X-mirror pin would be a tautology";
}

// Triangle: (1,0,0) +X, (0,1,0) up, (0,0,1) front. data URI is little-endian float32.
Vector<uint8> IsolatedYUpFrontGltf()
{
    static const char kJson[] = R"({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0]}],
  "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{
    "bufferView": 0,
    "componentType": 5126,
    "count": 3,
    "type": "VEC3",
    "max": [1, 1, 1],
    "min": [0, 0, 0]
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
    Vector<uint8> bytes(sizeof(kJson) - 1u);
    std::memcpy(bytes.data(), kJson, bytes.size());
    return bytes;
}

TEST(FbxAxisConversion, IsolatedGltfDefaultKeepsUpAndFront)
{
    const Vector<uint8> bytes = IsolatedYUpFrontGltf();
    ModelAsset asset(GUID::Generate(), std::filesystem::path{"up_front.gltf"});
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, bytes, DefaultFbxOptions()));
    ASSERT_GT(asset.GetMeshCount(), 0u);
    const auto& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    EXPECT_NEAR(mesh.Vertices[0].Position[0], -1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[0].Position[1], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[0].Position[2], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[0], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[1], 1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[2], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[0], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[1], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[2], 1.0f, 1e-5f);
}

TEST(FbxAxisConversion, IsolatedGltfBakeX90TurnsUpToForward)
{
    const Vector<uint8> bytes = IsolatedYUpFrontGltf();
    FbxLoaderOptions bakeX = DefaultFbxOptions();
    bakeX.Axis.BakeRotationDeg[0] = 90.0f;
    bakeX.Axis.BakeRotationAxisEnabled[0] = true;
    ModelAsset asset(GUID::Generate(), std::filesystem::path{"up_front.gltf"});
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, bytes, bakeX));
    ASSERT_GT(asset.GetMeshCount(), 0u);
    const auto& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    // Default X-mirror then Rx(90): (1,0,0)->(-1,0,0); (0,1,0)->(0,0,1); (0,0,1)->(0,-1,0).
    EXPECT_NEAR(mesh.Vertices[0].Position[0], -1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[0].Position[1], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[0].Position[2], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[0], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[1], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[2], 1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[0], 0.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[1], -1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[2], 0.0f, 1e-5f);
}

TEST(FbxAxisConversion, IsolatedGltfMirrorXOffMatchesSource)
{
    const Vector<uint8> bytes = IsolatedYUpFrontGltf();
    FbxLoaderOptions noMirror = DefaultFbxOptions();
    noMirror.Axis.MirrorAxis[0] = false;
    ModelAsset asset(GUID::Generate(), std::filesystem::path{"up_front.gltf"});
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, bytes, noMirror));
    ASSERT_GT(asset.GetMeshCount(), 0u);
    const auto& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    EXPECT_NEAR(mesh.Vertices[0].Position[0], 1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[1].Position[1], 1.0f, 1e-5f);
    EXPECT_NEAR(mesh.Vertices[2].Position[2], 1.0f, 1e-5f);
}

// Node translation keys (0,0,0) -> (1,0,1). Default Mirror X must negate X
// and keep +Z, same as LoadGLTF vertices.
Vector<uint8> IsolatedGltfPlusXTranslate()
{
    static const char kJson[] = R"({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Mover"}],
  "animations": [{
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
    "samplers": [{"input": 0, "output": 1, "interpolation": "LINEAR"}]
  }],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 2, "type": "SCALAR", "max": [1], "min": [0]},
    {"bufferView": 1, "componentType": 5126, "count": 2, "type": "VEC3"}
  ],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 8},
    {"buffer": 0, "byteOffset": 8, "byteLength": 24}
  ],
  "buffers": [{"byteLength": 32, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAgD8="}]
})";
    Vector<uint8> bytes(sizeof(kJson) - 1u);
    std::memcpy(bytes.data(), kJson, bytes.size());
    return bytes;
}

TEST(FbxAxisConversion, IsolatedGltfClipKeysMirrorX)
{
    const Vector<uint8> bytes = IsolatedGltfPlusXTranslate();
    AnimationClip clip(GUID::Generate(), std::filesystem::path{"plus_x.gltf"});
    ASSERT_TRUE(clip.LoadFromData(bytes));
    const AnimChannel* trans = nullptr;
    for (const AnimChannel& ch : clip.GetChannels())
    {
        if (ch.path == AnimPath::Translation && !ch.keys.empty())
        {
            trans = &ch;
            break;
        }
    }
    ASSERT_NE(trans, nullptr);
    const AnimKeyframe& last = trans->keys.back();
    EXPECT_LT(last.translation[0], 0.0f);
    EXPECT_NEAR(last.translation[1], 0.0f, 1e-5f);
    EXPECT_GT(last.translation[2], 0.0f);
}

TEST(FbxAxisConversion, SheepBakeXChangesAabb)
{
    const auto path = LicensedFbx("Sheep.fbx");
    if (path.empty())
        GTEST_SKIP() << "Sheep.fbx not in Assets/Models/FBXTest";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();

    ufbx_load_opts opts{};
    opts.ignore_embedded = true;
    ufbx_error err{};
    ufbx_scene* scene = ufbx_load_memory(bytes.data(), bytes.size(), &opts, &err);
    ASSERT_NE(scene, nullptr);
    ufbx_free_scene(scene);

    auto loadBakeX = [&](ModelAsset& m, float deg, bool enabled) {
        FbxLoaderOptions o = DefaultFbxOptions();
        o.Axis.BakeRotationDeg[0] = deg;
        o.Axis.BakeRotationAxisEnabled[0] = enabled;
        ASSERT_TRUE(LoadFixture(bytes, o, m));
    };

    ModelAsset def(GUID::Generate(), path);
    ModelAsset x90(GUID::Generate(), path);
    ModelAsset xm90(GUID::Generate(), path);
    ModelAsset x180(GUID::Generate(), path);
    loadBakeX(def, 0.0f, false);
    loadBakeX(x90, 90.0f, true);
    loadBakeX(xm90, -90.0f, true);
    loadBakeX(x180, 180.0f, true);
    ASSERT_GT(def.GetMeshCount(), 0u);

    float defMin[3], defMax[3], x90Min[3], x90Max[3];
    def.GetBoundingBox(defMin, defMax);
    x90.GetBoundingBox(x90Min, x90Max);
    const float defY = defMax[1] - defMin[1];
    const float defZ = defMax[2] - defMin[2];
    const float x90Y = x90Max[1] - x90Min[1];
    const float x90Z = x90Max[2] - x90Min[2];
    EXPECT_GT(std::fabs(x90Y - defY) + std::fabs(x90Z - defZ), 1e-3f)
        << "bake X 90 did not change Sheep Y/Z extents";
    // Default import is already Y-up with feet at the origin — not on its head.
    // X 90 swaps Y/Z extents (lays the mesh over); X 180 is the invert.
    EXPECT_NEAR(defMin[1], 0.0f, 0.05f);
    EXPECT_GT(defMax[1], 1.0f);
}

TEST(FbxAxisConversion, ReloadBakeReusesSkeletonAndRebindsClips)
{
    const auto path = LicensedFbx("Sheep.fbx");
    if (path.empty())
        GTEST_SKIP() << "Sheep.fbx not in Assets/Models/FBXTest";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();

    ModelAsset asset(GUID::Generate(), path);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), asset));
    const GameEngine::uint32 skeletonId = asset.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);
    auto& skelStore = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const auto* rest0 = skelStore.Get(skeletonId);
    ASSERT_NE(rest0, nullptr);
    ASSERT_GE(rest0->RestTranslation.size(), 3u);
    size_t boneBase = 0;
    bool foundBone = false;
    for (size_t i = 0; i + 2 < rest0->RestTranslation.size(); i += 3)
    {
        if (std::fabs(rest0->RestTranslation[i + 1]) > 0.05f
            || std::fabs(rest0->RestTranslation[i + 2]) > 0.05f)
        {
            boneBase = i;
            foundBone = true;
            break;
        }
    }
    ASSERT_TRUE(foundBone) << "no rest translation with Y/Z extent";
    const float identityY = rest0->RestTranslation[boneBase + 1];
    const float identityZ = rest0->RestTranslation[boneBase + 2];

    const GameEngine::GUID clipGuid = ModelAsset::DeriveEmbeddedClipGuid(asset.GetGUID(), 0);
    auto& clipStore = GameEngine::Engine::Renderer::ClipStore::Instance();
    const GameEngine::uint32 clipIndex = clipStore.GetIndexIfPresent(clipGuid);

    FbxLoaderOptions bakeX = DefaultFbxOptions();
    bakeX.Axis.BakeRotationDeg[0] = 90.0f;
    bakeX.Axis.BakeRotationAxisEnabled[0] = true;
    ASSERT_TRUE(LoadFixture(bytes, bakeX, asset));
    EXPECT_EQ(asset.GetSkeletonId(), skeletonId);
    const auto* rest90 = skelStore.Get(skeletonId);
    ASSERT_NE(rest90, nullptr);
    ASSERT_GT(rest90->RestTranslation.size(), boneBase + 2);
    EXPECT_NEAR(rest90->RestTranslation[boneBase + 1], -identityZ, 1e-3f);
    EXPECT_NEAR(rest90->RestTranslation[boneBase + 2], identityY, 1e-3f);

    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), asset));
    EXPECT_EQ(asset.GetSkeletonId(), skeletonId);
    const auto* restBack = skelStore.Get(skeletonId);
    ASSERT_NE(restBack, nullptr);
    ASSERT_GT(restBack->RestTranslation.size(), boneBase + 2);
    EXPECT_NEAR(restBack->RestTranslation[boneBase + 1], identityY, 1e-3f);
    EXPECT_NEAR(restBack->RestTranslation[boneBase + 2], identityZ, 1e-3f);

    if (clipIndex != 0)
    {
        EXPECT_EQ(clipStore.GetIndexIfPresent(clipGuid), clipIndex);
        ASSERT_NE(clipStore.Get(clipIndex), nullptr);
    }
}

TEST(FbxAxisConversion, AdoptReloadBakeKeepsSkeletonIdentity)
{
    const auto path = LicensedFbx("Sheep.fbx");
    if (path.empty())
        GTEST_SKIP() << "Sheep.fbx not in Assets/Models/FBXTest";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();

    const GUID guid = GUID::Generate();
    ModelAsset live(guid, path);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), live));
    const GameEngine::uint32 skeletonId = live.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);
    auto& skelStore = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const auto* rest0 = skelStore.Get(skeletonId);
    ASSERT_NE(rest0, nullptr);
    ASSERT_GE(rest0->RestTranslation.size(), 3u);
    size_t boneBase = 0;
    bool foundBone = false;
    for (size_t i = 0; i + 2 < rest0->RestTranslation.size(); i += 3)
    {
        if (std::fabs(rest0->RestTranslation[i + 1]) > 0.05f
            || std::fabs(rest0->RestTranslation[i + 2]) > 0.05f)
        {
            boneBase = i;
            foundBone = true;
            break;
        }
    }
    ASSERT_TRUE(foundBone) << "no rest translation with Y/Z extent";
    const float identityY = rest0->RestTranslation[boneBase + 1];
    const float identityZ = rest0->RestTranslation[boneBase + 2];

    FbxLoaderOptions bakeX = DefaultFbxOptions();
    bakeX.Axis.BakeRotationDeg[0] = 90.0f;
    bakeX.Axis.BakeRotationAxisEnabled[0] = true;
    ModelAsset staged(guid, path);
    ASSERT_TRUE(LoadFixture(bytes, bakeX, staged));
    ASSERT_NE(staged.GetSkeletonId(), 0u);
    EXPECT_NE(staged.GetSkeletonId(), skeletonId);

    ASSERT_TRUE(live.AdoptReload(staged));
    EXPECT_EQ(live.GetSkeletonId(), skeletonId);
    const auto* rest90 = skelStore.Get(skeletonId);
    ASSERT_NE(rest90, nullptr);
    ASSERT_GT(rest90->RestTranslation.size(), boneBase + 2);
    EXPECT_NEAR(rest90->RestTranslation[boneBase + 1], -identityZ, 1e-3f);
    EXPECT_NEAR(rest90->RestTranslation[boneBase + 2], identityY, 1e-3f);
}

TEST(FbxAxisConversion, StagingDecodeDoesNotReplaceLiveClipsUntilAdopt)
{
    const auto path = LicensedFbx("Sheep.fbx");
    if (path.empty())
        GTEST_SKIP() << "Sheep.fbx not in Assets/Models/FBXTest";
    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(path, bytes)) << path.string();

    const GUID guid = GUID::Generate();
    ModelAsset live(guid, path);
    ASSERT_TRUE(LoadFixture(bytes, DefaultFbxOptions(), live));

    const GUID clipGuid = ModelAsset::DeriveEmbeddedClipGuid(guid, 0);
    auto& clipStore = GameEngine::Engine::Renderer::ClipStore::Instance();
    const GameEngine::uint32 clipIndex = clipStore.GetIndexIfPresent(clipGuid);
    ASSERT_NE(clipIndex, 0u) << "Sheep.fbx must register an embedded clip";
    const auto liveClip = clipStore.Get(clipIndex);
    ASSERT_NE(liveClip, nullptr);
    const AnimationClip* const livePtr = liveClip.get();

    FbxLoaderOptions bakeX = DefaultFbxOptions();
    bakeX.Axis.BakeRotationDeg[0] = 90.0f;
    bakeX.Axis.BakeRotationAxisEnabled[0] = true;

    {
        ModelAsset discarded(guid, path);
        ASSERT_TRUE(LoadFixture(bytes, bakeX, discarded));
        ASSERT_NE(discarded.GetSkeletonId(), 0u);
        EXPECT_NE(discarded.GetSkeletonId(), live.GetSkeletonId());
        EXPECT_EQ(clipStore.Get(clipIndex).get(), livePtr)
            << "superseded worker decode must not replace the live ClipStore slot";
    }
    EXPECT_EQ(clipStore.Get(clipIndex).get(), livePtr)
        << "dropping a staging payload without Adopt must leave live clips in place";

    ModelAsset staged(guid, path);
    ASSERT_TRUE(LoadFixture(bytes, bakeX, staged));
    EXPECT_EQ(clipStore.Get(clipIndex).get(), livePtr)
        << "in-flight staging decode must not publish clip replacements";

    ASSERT_TRUE(live.AdoptReload(staged));
    EXPECT_EQ(clipStore.GetIndexIfPresent(clipGuid), clipIndex);
    const auto adopted = clipStore.Get(clipIndex);
    ASSERT_NE(adopted, nullptr);
    EXPECT_NE(adopted.get(), livePtr)
        << "AdoptReloadedPayload publishes the staged clip replacements";
}

// Every imported FBX triangle's index-order normal cross(p1 - p0, p2 - p0) agrees with its three
// corner vertex normals across source coordinate frames and mirroring options.
TEST(FbxAxisConversion, LoadFbxTriangleWindingMatchesVertexNormalsAcrossAxisConversions)
{
    constexpr float kFlatCubeMinCosine = 0.999f;
    struct SourceFrameCase
    {
        const char* Label;
        int UpAxis;
        int UpSign;
        int FrontAxis;
        int FrontSign;
        int CoordAxis;
        int CoordSign;
    };
    constexpr std::array<SourceFrameCase, 2> kSourceFrames = {{
        {"Y-up +Z-front RH", 1, 1, 2, 1, 0, 1},
        {"Z-up -Y-front RH", 2, 1, 1, -1, 0, 1},
    }};
    struct MirrorCase
    {
        const char* Label;
        bool MirrorX;
        bool MirrorY;
        bool MirrorZ;
        bool BakeRotation;
        bool ExpectedReverseWinding;
    };
    constexpr std::array<MirrorCase, 5> kMirrorCases = {{
        {"default MirrorX", true, false, false, false, true},
        {"no mirror", false, false, false, false, false},
        {"double mirror XY", true, true, false, false, false},
        {"triple mirror XYZ", true, true, true, false, true},
        {"default MirrorX with bake rotation", true, false, false, true, true},
    }};

    for (const SourceFrameCase& frame : kSourceFrames)
    {
        const Vector<uint8> bytes = GameEngine::TestFiles::ClosedUnitCubeFbxAscii(
            frame.UpAxis, frame.UpSign, frame.FrontAxis, frame.FrontSign, frame.CoordAxis, frame.CoordSign);

        ufbx_load_opts inspectOptions{};
        inspectOptions.load_external_files = false;
        inspectOptions.ignore_missing_external_files = true;
        ufbx_error inspectError{};
        ufbx_scene* inspectScene = ufbx_load_memory(bytes.data(), bytes.size(), &inspectOptions, &inspectError);
        ASSERT_NE(inspectScene, nullptr) << frame.Label;
        const ufbx_coordinate_axes parsedAxes = inspectScene->settings.axes;
        ufbx_free_scene(inspectScene);

        for (const MirrorCase& mirrorCase : kMirrorCases)
        {
            FbxLoaderOptions options = DefaultFbxOptions();
            options.Axis.MirrorAxis[0] = mirrorCase.MirrorX;
            options.Axis.MirrorAxis[1] = mirrorCase.MirrorY;
            options.Axis.MirrorAxis[2] = mirrorCase.MirrorZ;
            if (mirrorCase.BakeRotation)
            {
                options.Axis.BakeRotationDeg[0] = 90.0f;
                options.Axis.BakeRotationAxisEnabled[0] = true;
                options.Axis.BakeRotationDeg[1] = 45.0f;
                options.Axis.BakeRotationAxisEnabled[1] = true;
            }

            const std::string traceLabel = std::string(frame.Label) + " / " + mirrorCase.Label;
            const AxisConversion conversion = GameEngine::FbxImport::MakeEngineConversion(parsedAxes, options);
            EXPECT_EQ(conversion.reverseWinding, mirrorCase.ExpectedReverseWinding) << traceLabel;

            ModelAsset asset(GUID::Generate(), "unit_cube.fbx");
            ASSERT_TRUE(LoadFixture(bytes, options, asset)) << traceLabel;
            ASSERT_EQ(asset.GetMeshCount(), 1u) << traceLabel;
            const GameEngine::Mesh& mesh = asset.GetMesh(0);
            ASSERT_EQ(mesh.Indices.size(), 36u) << traceLabel;

            const GameEngine::TestUtils::MeshWindingSummary summary =
                GameEngine::TestUtils::ExpectTrianglesFaceVertexNormals(mesh, traceLabel);
            GameEngine::TestUtils::ExpectTrianglesFaceOutwardFromOrigin(mesh, traceLabel);
            EXPECT_EQ(summary.TriangleCount, 12u) << traceLabel;
            EXPECT_EQ(summary.DegenerateTriangles, 0u) << traceLabel;
            EXPECT_GT(summary.MinimumCornerCosine, kFlatCubeMinCosine) << traceLabel;
        }
    }
}

// The committed Maya ASCII fixture carries authored per-corner normals; every imported triangle
// must face those normals with both mirroring on and mirroring off.
TEST(FbxAxisConversion, MayaFixtureTriangleWindingMatchesAuthoredNormals)
{
    const std::filesystem::path fixture = MayaLodAsciiFixture();
    ASSERT_TRUE(std::filesystem::exists(fixture)) << fixture.string();

    Vector<uint8> bytes;
    ASSERT_TRUE(ReadAllBytes(fixture, bytes));

    for (const bool mirrorX : {true, false})
    {
        FbxLoaderOptions options = DefaultFbxOptions();
        options.Axis.MirrorAxis[0] = mirrorX;
        ModelAsset asset(GUID::Generate(), fixture);
        ASSERT_TRUE(LoadFixture(bytes, options, asset));
        ASSERT_GT(asset.GetMeshCount(), 0u);
        for (GameEngine::uint32 meshIndex = 0; meshIndex < asset.GetMeshCount(); ++meshIndex)
        {
            const std::string label =
                std::string(mirrorX ? "Maya fixture (MirrorX on) mesh " : "Maya fixture (MirrorX off) mesh ") +
                std::to_string(meshIndex);
            GameEngine::TestUtils::ExpectTrianglesFaceVertexNormals(asset.GetMesh(meshIndex), label);
        }
    }
}
