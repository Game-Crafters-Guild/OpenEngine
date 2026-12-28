// A glTF file with several skins loads onto one skeleton: each mesh follows the joints of its own skin, and a
// mesh whose skin binds the shared joints one rigid move away is moved into the skeleton's bind. A point keeps up
// to eight joints of its JOINTS_n sets. The joints place a skinned mesh, not its node; when one placement explains
// every joint, the import moves the mesh there, so its bind points and box are the drawn ones. Every file is a GLB
// built here; each check poses the skeleton and skins the vertices.

#include <gtest/gtest.h>

#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "EngineLogCapture.h"
#include "GltfAxisConversion.h"
#include "GltfTestFiles.h"
#include "Logger/Logger.h"
#include "ModelAssetFbxTestAccess.h"
#include "PosedSkinPositions.h"
#include "SkinBindRebase.h"
#include "Types/Fnv1a.h"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

// The nodes of every file: BodyA (mesh 0, skin 0), BodyB (mesh 1, skin 1 when the file has one), and the chain
// Root -> Arm -> Hand, each joint 1 unit along +X from its parent. A glTF node's index is its bone.
constexpr int kRoot = 2;
constexpr int kArm = 3;
constexpr int kHand = 4;
constexpr float kTolerance = 1e-4f;

// A skin: its joint nodes and their inverse binds, in glTF axes.
struct SkinSource
{
    std::vector<int> Joints;
    std::vector<glm::mat4> InverseBinds;
};

// A skinned triangle: its positions and, per vertex, the one joint of its skin that moves it. Without weights the
// primitive has JOINTS_0 and no WEIGHTS_0.
struct SkinnedTriangle
{
    std::array<glm::vec3, 3> Positions;
    std::array<uint16_t, 3> Joints;
    bool Weighted = true;
};

glm::mat4 Translation(float x, float y, float z)
{
    return glm::translate(glm::mat4(1.0f), glm::vec3(x, y, z));
}

// Skin 0 binds Root and Arm at rest. Mesh A has two vertices on Arm and one on Root.
SkinSource FirstSkin()
{
    return {{kRoot, kArm}, {glm::mat4(1.0f), Translation(-1.0f, 0.0f, 0.0f)}};
}

SkinnedTriangle TriangleA()
{
    return {{glm::vec3(2.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(2.0f, 1.0f, 0.0f)}, {1u, 0u, 1u}};
}

// The BIN chunk, its buffer views and its accessors, one view per accessor.
struct GlbParts
{
    std::string Bin;
    std::string Views;
    std::string Accessors;
    size_t Count = 0;

    size_t Add(const void* data, size_t bytes, int componentType, size_t count, const char* type,
               const std::string& bounds = {})
    {
        const char* separator = Count > 0 ? "," : "";
        Views += separator + std::string(R"({"buffer":0,"byteOffset":)") + std::to_string(Bin.size()) +
                 R"(,"byteLength":)" + std::to_string(bytes) + "}";
        Accessors += separator + std::string(R"({"bufferView":)") + std::to_string(Count) + R"(,"componentType":)" +
                     std::to_string(componentType) + R"(,"count":)" + std::to_string(count) + R"(,"type":")" + type +
                     "\"" + bounds + "}";
        Bin.append(static_cast<const char*>(data), bytes);
        return Count++;
    }
};

std::string Vec3Json(const glm::vec3& value)
{
    return "[" + std::to_string(value.x) + "," + std::to_string(value.y) + "," + std::to_string(value.z) + "]";
}

// The POSITION accessor of `positions`, with the bounds glTF requires.
size_t AddPositions(GlbParts& parts, const std::array<glm::vec3, 3>& positions)
{
    glm::vec3 low = positions[0];
    glm::vec3 high = positions[0];
    for (const glm::vec3& position : positions)
    {
        low = glm::min(low, position);
        high = glm::max(high, position);
    }
    return parts.Add(positions.data(), sizeof(positions), 5126, 3, "VEC3",
                     R"(,"min":)" + Vec3Json(low) + R"(,"max":)" + Vec3Json(high));
}

// The primitive attributes of `triangle`, each vertex weighted 1 to its one joint.
std::string AddTriangle(GlbParts& parts, const SkinnedTriangle& triangle)
{
    std::array<uint16_t, 12> joints{};
    std::array<float, 12> weights{};
    for (size_t vertex = 0; vertex < 3; ++vertex)
    {
        joints[vertex * 4] = triangle.Joints[vertex];
        weights[vertex * 4] = 1.0f;
    }
    const size_t position = AddPositions(parts, triangle.Positions);
    const size_t joint = parts.Add(joints.data(), sizeof(joints), 5123, 3, "VEC4");
    std::string attributes = R"({"POSITION":)" + std::to_string(position) + R"(,"JOINTS_0":)" + std::to_string(joint);
    if (triangle.Weighted)
        attributes += R"(,"WEIGHTS_0":)" + std::to_string(parts.Add(weights.data(), sizeof(weights), 5126, 3, "VEC4"));
    return attributes + "}";
}

std::string AddSkin(GlbParts& parts, const SkinSource& skin)
{
    std::string joints;
    for (size_t index = 0; index < skin.Joints.size(); ++index)
        joints += (index > 0 ? "," : "") + std::to_string(skin.Joints[index]);
    const size_t binds = parts.Add(skin.InverseBinds.data(), skin.InverseBinds.size() * sizeof(glm::mat4), 5126,
                                   skin.InverseBinds.size(), "MAT4");
    return R"({"joints":[)" + joints + R"(],"inverseBindMatrices":)" + std::to_string(binds) + "}";
}

// A GLB of the nodes above with `meshes`, `skins` and the node `bodyB`, its arrays in `parts`.
Vector<uint8> SkinsGlb(const GlbParts& parts, const std::string& meshes, const std::string& skins,
                       const std::string& bodyB)
{
    const std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1,2]}],"nodes":[{"name":"BodyA","mesh":0,"skin":0},)" +
        bodyB +
        R"(,{"name":"Root","children":[3]},{"name":"Arm","translation":[1,0,0],"children":[4]},{"name":"Hand","translation":[1,0,0]}],)"
        R"("meshes":[)" + meshes + R"(],"skins":[)" + skins + R"(],"accessors":[)" + parts.Accessors +
        R"(],"bufferViews":[)" + parts.Views + R"(],"buffers":[{"byteLength":)" + std::to_string(parts.Bin.size()) +
        "}]}";
    const std::string glb = TestFiles::BinaryGltf(json, parts.Bin);
    return Vector<uint8>(glb.begin(), glb.end());
}

// A GLB of mesh A on skin 0 and, when `secondSkin` is set, mesh B on it.
Vector<uint8> SkinnedFile(const SkinSource* secondSkin, const SkinnedTriangle* triangleB)
{
    GlbParts parts;
    std::string meshes = R"({"name":"BodyA","primitives":[{"attributes":)" + AddTriangle(parts, TriangleA()) + "}]}";
    std::string skins = AddSkin(parts, FirstSkin());
    std::string bodyB = R"({"name":"BodyB"})";
    if (secondSkin)
    {
        meshes += R"(,{"name":"BodyB","primitives":[{"attributes":)" + AddTriangle(parts, *triangleB) + "}]}";
        skins += "," + AddSkin(parts, *secondSkin);
        bodyB = R"({"name":"BodyB","mesh":1,"skin":1})";
    }
    return SkinsGlb(parts, meshes, skins, bodyB);
}

// JOINTS_n and WEIGHTS_n of a triangle: four joints and four weights for each of its three points.
struct InfluenceSet
{
    std::array<uint16_t, 12> Joints{};
    std::array<float, 12> Weights{};
};

// The same four joints and weights at every point.
InfluenceSet SameAtEveryPoint(const std::array<uint16_t, 4>& joints, const std::array<float, 4>& weights)
{
    InfluenceSet set;
    for (size_t point = 0; point < 3; ++point)
    {
        std::copy(joints.begin(), joints.end(), set.Joints.begin() + point * 4);
        std::copy(weights.begin(), weights.end(), set.Weights.begin() + point * 4);
    }
    return set;
}

// A primitive of triangle A's positions with JOINTS_n and WEIGHTS_n for each set n of `sets`.
std::string AddInfluencePrimitive(GlbParts& parts, const std::vector<InfluenceSet>& sets)
{
    const size_t position = AddPositions(parts, TriangleA().Positions);
    std::string attributes = R"({"attributes":{"POSITION":)" + std::to_string(position);
    for (size_t set = 0; set < sets.size(); ++set)
    {
        const std::string n = std::to_string(set);
        const size_t joints = parts.Add(sets[set].Joints.data(), sizeof(sets[set].Joints), 5123, 3, "VEC4");
        const size_t weights = parts.Add(sets[set].Weights.data(), sizeof(sets[set].Weights), 5126, 3, "VEC4");
        attributes += R"(,"JOINTS_)" + n + R"(":)" + std::to_string(joints) + R"(,"WEIGHTS_)" + n + R"(":)" +
                      std::to_string(weights);
    }
    return attributes + "}}";
}

// Skin 1 lists Arm before Root, with the same binds as skin 0.
SkinSource ArmFirstSkin()
{
    return {{kArm, kRoot}, {Translation(-1.0f, 0.0f, 0.0f), glm::mat4(1.0f)}};
}

// A GLB of BodyA on skin 0 with `primitivesA` primitives of `setsA` and, when `setsB` is set, BodyB on
// ArmFirstSkin with one primitive of it.
Vector<uint8> InfluenceFile(const std::vector<InfluenceSet>& setsA, size_t primitivesA,
                            const std::vector<InfluenceSet>* setsB)
{
    GlbParts parts;
    std::string primitives;
    for (size_t primitive = 0; primitive < primitivesA; ++primitive)
        primitives += (primitive > 0 ? "," : "") + AddInfluencePrimitive(parts, setsA);
    std::string meshes = R"({"name":"BodyA","primitives":[)" + primitives + "]}";
    std::string skins = AddSkin(parts, FirstSkin());
    std::string bodyB = R"({"name":"BodyB"})";
    if (setsB)
    {
        meshes += R"(,{"name":"BodyB","primitives":[)" + AddInfluencePrimitive(parts, *setsB) + "]}";
        skins += "," + AddSkin(parts, ArmFirstSkin());
        bodyB = R"({"name":"BodyB","mesh":1,"skin":1})";
    }
    return SkinsGlb(parts, meshes, skins, bodyB);
}

struct LoadedFile
{
    std::unique_ptr<ModelAsset> Asset;
    std::vector<std::string> Lines;
    const Animation::SkeletonData* Skeleton = nullptr;

    const Mesh* MeshNamed(const std::string& name) const
    {
        for (uint32 index = 0; index < Asset->GetMeshCount(); ++index)
        {
            if (Asset->GetMesh(index).Name == name)
                return &Asset->GetMesh(index);
        }
        return nullptr;
    }
};

// Loads `bytes` with default options, capturing warnings.
LoadedFile Load(const Vector<uint8>& bytes)
{
    LoadedFile file;
    file.Asset = std::make_unique<ModelAsset>(GUID::Generate(), "skins.glb");
    {
        TestLog::ScopedEngineLogCapture capture(&file.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfSkinJointsTests sink is live");
        EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(*file.Asset, bytes, FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    file.Skeleton = Engine::Renderer::SkeletonStore::Instance().Get(file.Asset->GetSkeletonId());
    return file;
}

uint64 UnsaltedParseOptionsHash()
{
    return Hashing::Fnv1a64Value(HashFbxLoaderOptions(FbxLoaderOptions{}), kGltfImportGeometryVersion);
}

const glm::quat kQuarterTurnAboutZ = glm::angleAxis(glm::half_pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f));

// Where each vertex of `mesh` lands when Arm turns a quarter about engine +Z from the rest pose.
std::vector<glm::vec3> PosedWithArmTurned(const Animation::SkeletonData& skeleton, const Mesh& mesh)
{
    return TestPoses::PosedSkinPositions(skeleton, mesh, kArm, kQuarterTurnAboutZ);
}

void ExpectNear(const glm::vec3& actual, const glm::vec3& expected, const std::string& what)
{
    EXPECT_NEAR(actual.x, expected.x, kTolerance) << what;
    EXPECT_NEAR(actual.y, expected.y, kTolerance) << what;
    EXPECT_NEAR(actual.z, expected.z, kTolerance) << what;
}

// Each posed vertex of BodyB lands where the same vertex of BodyA lands, for the vertices `compared`.
void ExpectBodyBPosedAsBodyA(const LoadedFile& file, std::initializer_list<size_t> compared)
{
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* bodyA = file.MeshNamed("BodyA");
    const Mesh* bodyB = file.MeshNamed("BodyB");
    ASSERT_NE(bodyA, nullptr);
    ASSERT_NE(bodyB, nullptr);
    const std::vector<glm::vec3> posedA = PosedWithArmTurned(*file.Skeleton, *bodyA);
    const std::vector<glm::vec3> posedB = PosedWithArmTurned(*file.Skeleton, *bodyB);
    ASSERT_EQ(posedA.size(), 3u);
    ASSERT_EQ(posedB.size(), 3u);

    // BodyA's first vertex lies 1 unit past Arm along Arm's bone, so it turns a quarter about Arm.
    const glm::vec3 arm(file.Skeleton->RestTranslation[kArm * 3u], file.Skeleton->RestTranslation[kArm * 3u + 1u],
                        file.Skeleton->RestTranslation[kArm * 3u + 2u]);
    const glm::vec3 bindA(bodyA->Vertices[0].Position[0], bodyA->Vertices[0].Position[1],
                          bodyA->Vertices[0].Position[2]);
    ExpectNear(posedA[0], arm + kQuarterTurnAboutZ * (bindA - arm), "premise: BodyA's vertex 0 turns with Arm");

    for (size_t vertex : compared)
        ExpectNear(posedB[vertex], posedA[vertex], "BodyB vertex " + std::to_string(vertex));
}

// Skin 1 lists Arm before Root; BodyB's vertices name Arm as its joint 0. Each lands where BodyA's lands.
TEST(GltfSkinJoints, ASecondSkinInAnotherOrderMovesItsMeshByItsOwnJoints)
{
    const SkinSource second{{kArm, kRoot}, {Translation(-1.0f, 0.0f, 0.0f), glm::mat4(1.0f)}};
    const SkinnedTriangle triangle{TriangleA().Positions, {0u, 1u, 0u}};
    const LoadedFile file = Load(SkinnedFile(&second, &triangle));
    ExpectBodyBPosedAsBodyA(file, {0u, 1u, 2u});
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash())
        << "a joint remap keeps the vertices, so the cooked LODs stay valid";
}

// Skin 1 holds Hand, which skin 0 lacks: the skeleton's joints grow by Hand, and BodyB's Hand vertices turn with Arm.
TEST(GltfSkinJoints, AJointOnlyTheSecondSkinHoldsJoinsTheSkeleton)
{
    const SkinSource second{{kHand, kArm}, {Translation(-2.0f, 0.0f, 0.0f), Translation(-1.0f, 0.0f, 0.0f)}};
    const SkinnedTriangle triangle{TriangleA().Positions, {0u, 1u, 0u}};
    const LoadedFile file = Load(SkinnedFile(&second, &triangle));
    ASSERT_NE(file.Skeleton, nullptr);
    ASSERT_EQ(file.Skeleton->SkinJointCount, 3u);
    ASSERT_EQ(file.Skeleton->JointNodes.size(), 3u);
    EXPECT_EQ(file.Skeleton->JointNodes[0], static_cast<uint32>(kRoot));
    EXPECT_EQ(file.Skeleton->JointNodes[1], static_cast<uint32>(kArm));
    EXPECT_EQ(file.Skeleton->JointNodes[2], static_cast<uint32>(kHand));
    // Vertex 1 is on Arm in BodyB and on Root in BodyA, so only the Hand vertices compare.
    ExpectBodyBPosedAsBodyA(file, {0u, 2u});
}

// Skin 1 binds Root and Arm one rigid move D away (a quarter turn about Y and 2 units along Z), and BodyB is
// authored in that frame. BodyB is moved into the skeleton's bind and lands where BodyA lands.
TEST(GltfSkinJoints, ASecondSkinBoundOneRigidMoveAwayIsMovedIntoTheSkeletonsBind)
{
    const glm::mat4 move =
        Translation(0.0f, 0.0f, 2.0f) * glm::rotate(glm::mat4(1.0f), glm::half_pi<float>(), glm::vec3(0.0f, 1.0f, 0.0f));
    const SkinSource second{{kRoot, kArm}, {move, Translation(-1.0f, 0.0f, 0.0f) * move}};
    SkinnedTriangle triangle = TriangleA();
    for (glm::vec3& position : triangle.Positions)
        position = glm::vec3(glm::inverse(move) * glm::vec4(position, 1.0f));
    const LoadedFile file = Load(SkinnedFile(&second, &triangle));
    ExpectBodyBPosedAsBodyA(file, {0u, 1u, 2u});
    EXPECT_NE(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash())
        << "moved vertices must not read the LODs cooked from the old ones";
}

// The same move, but BodyB has joints and no weights: it is not skinned, so it is placed by its node and keeps
// its vertices and the file keeps its cooked-LOD key.
TEST(GltfSkinJoints, AMeshWithJointsButNoWeightsIsNotMoved)
{
    const glm::mat4 move =
        Translation(0.0f, 0.0f, 2.0f) * glm::rotate(glm::mat4(1.0f), glm::half_pi<float>(), glm::vec3(0.0f, 1.0f, 0.0f));
    const SkinSource second{{kRoot, kArm}, {move, Translation(-1.0f, 0.0f, 0.0f) * move}};
    SkinnedTriangle triangle = TriangleA();
    for (glm::vec3& position : triangle.Positions)
        position = glm::vec3(glm::inverse(move) * glm::vec4(position, 1.0f));
    triangle.Weighted = false;
    const LoadedFile file = Load(SkinnedFile(&second, &triangle));
    const Mesh* bodyB = file.MeshNamed("BodyB");
    ASSERT_NE(bodyB, nullptr);
    EXPECT_FALSE(bodyB->IsSkinned());
    ASSERT_EQ(bodyB->Vertices.size(), 3u);
    const ModelImport::AxisConversion toEngine =
        ModelImport::MakeEngineConversion(GltfImport::SourceConversion(), FbxLoaderOptions{}.Axis);
    for (size_t vertex = 0; vertex < 3u; ++vertex)
    {
        const glm::vec3& authored = triangle.Positions[vertex];
        const ModelImport::Vec3 expected =
            ModelImport::ConvertVec3({authored.x, authored.y, authored.z}, toEngine, 1.0f);
        const float* position = bodyB->Vertices[vertex].Position;
        ExpectNear(glm::vec3(position[0], position[1], position[2]), glm::vec3(expected.x, expected.y, expected.z),
                   "BodyB vertex " + std::to_string(vertex));
    }
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
}

// Skin 1 binds Root 2 units and Arm 5 units along Z away: no one move explains both. The file loads, BodyB keeps
// the skeleton's binds, and one warning names it.
TEST(GltfSkinJoints, ASecondSkinThatNoOneMoveExplainsWarnsByName)
{
    const SkinSource second{{kRoot, kArm},
                            {Translation(0.0f, 0.0f, 2.0f), Translation(-1.0f, 0.0f, 0.0f) * Translation(0.0f, 0.0f, 5.0f)}};
    const SkinnedTriangle triangle = TriangleA();
    const LoadedFile file = Load(SkinnedFile(&second, &triangle));
    ExpectBodyBPosedAsBodyA(file, {0u, 1u, 2u});
    size_t warnings = 0;
    for (const std::string& line : file.Lines)
        warnings += line.find("mesh 'BodyB' binds its joints otherwise") != std::string::npos ? 1u : 0u;
    EXPECT_EQ(warnings, 1u);
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
}

// A file with one skin keeps its joint numbers, its skeleton's joints and its cooked-LOD key.
TEST(GltfSkinJoints, AFileWithOneSkinKeepsItsJointsAndKey)
{
    const LoadedFile file = Load(SkinnedFile(nullptr, nullptr));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    const std::vector<uint16> expected{1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u};
    EXPECT_EQ(std::vector<uint16>(bodyA->Joints0.begin(), bodyA->Joints0.end()), expected);
    EXPECT_EQ(file.Skeleton->SkinJointCount, 2u);
    EXPECT_EQ(file.Skeleton->JointNodes, (std::vector<uint32>{kRoot, kArm}));
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
}

// A move with a quarter turn about Y, a two-fold uniform scale and 2 units along Z is found from two binds and
// moves a mesh: its position and position delta by the whole move, its normal, tangent and normal delta by the
// turn alone (still unit length, handedness kept), its bounds to the moved vertex. A mirror or a stretch is no move.
TEST(GltfSkinJoints, AUniformlyScaledMoveTurnsNormalsAndScalesFaceShapeDeltas)
{
    const glm::mat4 turn = glm::rotate(glm::mat4(1.0f), glm::half_pi<float>(), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 move = Translation(0.0f, 0.0f, 2.0f) * turn * glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
    const auto matchFor = [](const glm::mat4& meshMove)
    {
        const std::array<glm::mat4, 2> skeleton{glm::mat4(1.0f), Translation(-1.0f, 0.0f, 0.0f)};
        const std::array<SkinBindPair, 2> pairs{SkinBindPair{skeleton[0], skeleton[0] * meshMove},
                                                SkinBindPair{skeleton[1], skeleton[1] * meshMove}};
        return MatchSkinBinds(pairs);
    };
    const SkinBindMatch match = matchFor(move);
    ASSERT_EQ(match.Fit, SkinBindFit::Rebased);
    EXPECT_EQ(matchFor(glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f))).Fit, SkinBindFit::Unexplained);
    EXPECT_EQ(matchFor(glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f))).Fit, SkinBindFit::Unexplained);

    Mesh mesh;
    Vertex& vertex = mesh.Vertices.emplace_back();
    const float position[3] = {1.0f, 0.0f, 0.0f};
    const float normal[3] = {1.0f, 0.0f, 0.0f};
    const float tangent[4] = {0.0f, 1.0f, 0.0f, -1.0f};
    std::copy(std::begin(position), std::end(position), vertex.Position);
    std::copy(std::begin(normal), std::end(normal), vertex.Normal);
    std::copy(std::begin(tangent), std::end(tangent), vertex.Tangent);
    mesh.MorphTargets.push_back({"Smile", {0u}, {1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {}});
    RebaseSkinnedMesh(mesh, match.Rebase);

    // The quarter turn about Y takes +X to -Z and +Z to +X.
    const Vertex& moved = mesh.Vertices[0];
    ExpectNear(glm::vec3(moved.Position[0], moved.Position[1], moved.Position[2]), glm::vec3(0.0f, 0.0f, 0.0f),
               "position: 2 * (0, 0, -1) + (0, 0, 2)");
    ExpectNear(glm::vec3(moved.Normal[0], moved.Normal[1], moved.Normal[2]), glm::vec3(0.0f, 0.0f, -1.0f), "normal");
    ExpectNear(glm::vec3(moved.Tangent[0], moved.Tangent[1], moved.Tangent[2]), glm::vec3(0.0f, 1.0f, 0.0f), "tangent");
    EXPECT_EQ(moved.Tangent[3], -1.0f) << "handedness";
    const MorphTarget& smile = mesh.MorphTargets[0];
    ExpectNear(glm::vec3(smile.PositionDeltas[0], smile.PositionDeltas[1], smile.PositionDeltas[2]),
               glm::vec3(0.0f, 0.0f, -2.0f), "position delta");
    ExpectNear(glm::vec3(smile.NormalDeltas[0], smile.NormalDeltas[1], smile.NormalDeltas[2]),
               glm::vec3(1.0f, 0.0f, 0.0f), "normal delta");
    ExpectNear(glm::vec3(mesh.MinBounds[0], mesh.MinBounds[1], mesh.MinBounds[2]), glm::vec3(0.0f), "low bound");
    ExpectNear(glm::vec3(mesh.MaxBounds[0], mesh.MaxBounds[1], mesh.MaxBounds[2]), glm::vec3(0.0f), "high bound");
}

// Each point of BodyA puts weight 0.25 on Root in set 0 and 0.25 on Arm in set 1.
std::vector<InfluenceSet> RootThenArm()
{
    return {SameAtEveryPoint({0u, 0u, 0u, 0u}, {0.25f, 0.0f, 0.0f, 0.0f}),
            SameAtEveryPoint({1u, 0u, 0u, 0u}, {0.25f, 0.0f, 0.0f, 0.0f})};
}

// Each posed point of `mesh` lies halfway between its bind position and its bind position turned with Arm.
void ExpectHalfOnArm(const Animation::SkeletonData& skeleton, const Mesh& mesh, const std::string& what)
{
    const std::vector<glm::vec3> posed = PosedWithArmTurned(skeleton, mesh);
    ASSERT_EQ(posed.size(), 3u);
    const glm::vec3 arm(skeleton.RestTranslation[kArm * 3u], skeleton.RestTranslation[kArm * 3u + 1u],
                        skeleton.RestTranslation[kArm * 3u + 2u]);
    for (size_t vertex = 0; vertex < 3u; ++vertex)
    {
        const glm::vec3 bind(mesh.Vertices[vertex].Position[0], mesh.Vertices[vertex].Position[1],
                             mesh.Vertices[vertex].Position[2]);
        ExpectNear(posed[vertex], 0.5f * bind + 0.5f * (arm + kQuarterTurnAboutZ * (bind - arm)),
                   what + " vertex " + std::to_string(vertex));
    }
}

// JOINTS_1 and WEIGHTS_1 are read: the eight weights of a point are normalized together, and the point follows
// both sets. The cooked-LOD key stays: the vertices do not move.
TEST(GltfSkinJoints, ASecondSetOfJointsIsWeightedWithTheFirst)
{
    const LoadedFile file = Load(InfluenceFile(RootThenArm(), 1u, nullptr));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    ASSERT_TRUE(bodyA->HasSkinning1());
    for (size_t vertex = 0; vertex < 3u; ++vertex)
    {
        float sum = 0.0f;
        for (size_t influence = 0; influence < 4u; ++influence)
            sum += bodyA->Weights0[vertex * 4u + influence] + bodyA->Weights1[vertex * 4u + influence];
        EXPECT_NEAR(sum, 1.0f, 1e-6f) << "vertex " << vertex;
        EXPECT_EQ(bodyA->Weights0[vertex * 4u], 0.5f);
        EXPECT_EQ(bodyA->Weights1[vertex * 4u], 0.5f);
        EXPECT_EQ(bodyA->Joints1[vertex * 4u], 1u);
    }
    ExpectHalfOnArm(*file.Skeleton, *bodyA, "BodyA");
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
}

// BodyB's skin lists Arm before Root, so its sets name Root as 1 and Arm as 0. Both sets are numbered by the
// skeleton's joints, and BodyB lands where BodyA lands.
TEST(GltfSkinJoints, ASecondSetOfJointsOfALaterSkinTakesTheSkeletonsNumbers)
{
    const std::vector<InfluenceSet> setsB{SameAtEveryPoint({1u, 0u, 0u, 0u}, {0.25f, 0.0f, 0.0f, 0.0f}),
                                          SameAtEveryPoint({0u, 0u, 0u, 0u}, {0.25f, 0.0f, 0.0f, 0.0f})};
    const LoadedFile file = Load(InfluenceFile(RootThenArm(), 1u, &setsB));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* bodyB = file.MeshNamed("BodyB");
    ASSERT_NE(bodyB, nullptr);
    ASSERT_TRUE(bodyB->HasSkinning1());
    ExpectHalfOnArm(*file.Skeleton, *bodyB, "BodyB");
}

// Three sets offer twelve weights a point. The eight largest are kept in set order and normalized together; one
// warning names the mesh, although both of its primitives drop weights.
TEST(GltfSkinJoints, AThirdSetKeepsTheEightLargestWeightsAndWarnsOnce)
{
    const std::vector<InfluenceSet> sets{SameAtEveryPoint({0u, 1u, 0u, 1u}, {0.10f, 0.09f, 0.08f, 0.07f}),
                                         SameAtEveryPoint({1u, 0u, 1u, 0u}, {0.06f, 0.05f, 0.04f, 0.03f}),
                                         SameAtEveryPoint({1u, 1u, 0u, 0u}, {0.20f, 0.01f, 0.02f, 0.11f})};
    const LoadedFile file = Load(InfluenceFile(sets, 2u, nullptr));
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    ASSERT_TRUE(bodyA->HasSkinning1());
    const std::array<float, 8> kept{0.10f, 0.09f, 0.08f, 0.07f, 0.06f, 0.05f, 0.20f, 0.11f};
    const std::array<uint16, 8> keptJoints{0u, 1u, 0u, 1u, 1u, 0u, 1u, 0u};
    float sum = 0.0f;
    for (float weight : kept)
        sum += weight;
    for (size_t vertex = 0; vertex < 3u; ++vertex)
    {
        for (size_t influence = 0; influence < 8u; ++influence)
        {
            const bool firstSet = influence < 4u;
            const size_t element = vertex * 4u + influence % 4u;
            EXPECT_NEAR((firstSet ? bodyA->Weights0 : bodyA->Weights1)[element], kept[influence] / sum, 1e-6f)
                << "vertex " << vertex << " influence " << influence;
            EXPECT_EQ((firstSet ? bodyA->Joints0 : bodyA->Joints1)[element], keptJoints[influence])
                << "vertex " << vertex << " influence " << influence;
        }
    }
    size_t warnings = 0;
    for (const std::string& line : file.Lines)
    {
        const bool named = line.find("mesh 'BodyA' gives a point more than eight weighted joints") != std::string::npos;
        warnings += named ? 1u : 0u;
    }
    EXPECT_EQ(warnings, 1u);
}

// One set keeps the bytes of the four-way division, and a second set of zero weights changes nothing: the mesh
// keeps the four-weight layout.
TEST(GltfSkinJoints, OneSetKeepsItsBytesAndAnEmptySecondSetAddsNothing)
{
    const InfluenceSet first = SameAtEveryPoint({0u, 1u, 0u, 1u}, {0.5f, 0.3f, 0.1f, 0.05f});
    std::vector<float> expected;
    for (size_t vertex = 0; vertex < 3u; ++vertex)
    {
        const float* weights = first.Weights.data() + vertex * 4u;
        const float sum = weights[0] + weights[1] + weights[2] + weights[3];
        for (size_t influence = 0; influence < 4u; ++influence)
            expected.push_back(weights[influence] / sum);
    }
    const std::vector<uint16> expectedJoints(first.Joints.begin(), first.Joints.end());
    const InfluenceSet empty = SameAtEveryPoint({1u, 1u, 1u, 1u}, {0.0f, 0.0f, 0.0f, 0.0f});
    const std::array<std::vector<InfluenceSet>, 2> files{std::vector<InfluenceSet>{first},
                                                         std::vector<InfluenceSet>{first, empty}};
    for (const std::vector<InfluenceSet>& sets : files)
    {
        const LoadedFile file = Load(InfluenceFile(sets, 1u, nullptr));
        const Mesh* bodyA = file.MeshNamed("BodyA");
        ASSERT_NE(bodyA, nullptr);
        ASSERT_TRUE(bodyA->IsSkinned());
        EXPECT_EQ(std::vector<float>(bodyA->Weights0.begin(), bodyA->Weights0.end()), expected)
            << sets.size() << " sets";
        EXPECT_EQ(std::vector<uint16>(bodyA->Joints0.begin(), bodyA->Joints0.end()), expectedJoints);
        EXPECT_TRUE(bodyA->Joints1.empty());
        EXPECT_TRUE(bodyA->Weights1.empty());
        EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
    }
}

// Three sets of equal weights offer twelve a point: the eight of sets 0 and 1 stay, and set 2 is dropped.
TEST(GltfSkinJoints, ATieKeepsTheEarlierSet)
{
    const std::array<float, 4> quarters{0.25f, 0.25f, 0.25f, 0.25f};
    const std::vector<InfluenceSet> sets{SameAtEveryPoint({0u, 0u, 0u, 0u}, quarters),
                                         SameAtEveryPoint({1u, 1u, 1u, 1u}, quarters),
                                         SameAtEveryPoint({0u, 0u, 0u, 0u}, quarters)};
    const LoadedFile file = Load(InfluenceFile(sets, 1u, nullptr));
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    ASSERT_TRUE(bodyA->HasSkinning1());
    EXPECT_EQ(std::vector<uint16>(bodyA->Joints0.begin(), bodyA->Joints0.end()), std::vector<uint16>(12u, 0u));
    EXPECT_EQ(std::vector<uint16>(bodyA->Joints1.begin(), bodyA->Joints1.end()), std::vector<uint16>(12u, 1u));
}

// A GLB of BodyA on skin 0: one primitive of `sets` and attribute `name`, an accessor of `type` whose joints are
// all 0.
Vector<uint8> InfluenceFileWithJoints(const std::vector<InfluenceSet>& sets, const std::string& name,
                                      const char* type)
{
    GlbParts parts;
    std::string primitive = AddInfluencePrimitive(parts, sets);
    const std::array<uint16_t, 12> joints{};
    const size_t accessor = parts.Add(joints.data(), sizeof(joints), 5123, 3, type);
    primitive.insert(primitive.size() - 2u, ",\"" + name + "\":" + std::to_string(accessor));
    const std::string meshes = R"({"name":"BodyA","primitives":[)" + primitive + "]}";
    return SkinsGlb(parts, meshes, AddSkin(parts, FirstSkin()), R"({"name":"BodyB"})");
}

// True when one line of `lines` holds `text`.
bool AnyLineHolds(const std::vector<std::string>& lines, const std::string& text)
{
    return std::any_of(lines.begin(), lines.end(),
                       [&text](const std::string& line) { return line.find(text) != std::string::npos; });
}

// JOINTS_1 without WEIGHTS_1 is left out with one warning, and the mesh keeps set 0.
TEST(GltfSkinJoints, AJointSetWithoutWeightsIsLeftOutWithAWarning)
{
    const InfluenceSet first = SameAtEveryPoint({1u, 0u, 0u, 0u}, {1.0f, 0.0f, 0.0f, 0.0f});
    const LoadedFile file = Load(InfluenceFileWithJoints({first}, "JOINTS_1", "VEC4"));
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    EXPECT_TRUE(bodyA->IsSkinned());
    EXPECT_FALSE(bodyA->HasSkinning1());
    EXPECT_TRUE(AnyLineHolds(file.Lines, "mesh 'BodyA' leaves out joint set 1: it has JOINTS_1 without WEIGHTS_1; "
                                         "the mesh keeps its whole sets. Export it again"));
}

// A JOINTS_1 accessor that is not VEC4 refuses the file, as one of JOINTS_0 does.
TEST(GltfSkinJoints, AJointSetThatIsNotVec4RefusesTheFile)
{
    const InfluenceSet first = SameAtEveryPoint({1u, 0u, 0u, 0u}, {1.0f, 0.0f, 0.0f, 0.0f});
    ModelAsset asset(GUID::Generate(), "skins.glb");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfSkinJointsTests sink is live");
        EXPECT_FALSE(ModelAssetFbxTestAccess::LoadGltf(asset, InfluenceFileWithJoints({first}, "JOINTS_1", "VEC2"),
                                                       FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    EXPECT_TRUE(AnyLineHolds(lines, "has an accessor for JOINTS_1 that is not VEC4; re-export it."));
}

// A weight that is not a finite number counts as 0, with one warning: the point follows its other joint alone.
TEST(GltfSkinJoints, AWeightThatIsNotFiniteCountsAsZero)
{
    const std::vector<InfluenceSet> sets{
        SameAtEveryPoint({1u, 0u, 0u, 0u}, {1.0f, 0.0f, 0.0f, 0.0f}),
        SameAtEveryPoint({0u, 0u, 0u, 0u}, {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 0.0f})};
    const LoadedFile file = Load(InfluenceFile(sets, 1u, nullptr));
    const Mesh* bodyA = file.MeshNamed("BodyA");
    ASSERT_NE(bodyA, nullptr);
    EXPECT_FALSE(bodyA->HasSkinning1());
    for (size_t vertex = 0; vertex < 3u; ++vertex)
        EXPECT_EQ(bodyA->Weights0[vertex * 4u], 1.0f) << "vertex " << vertex;
    EXPECT_TRUE(AnyLineHolds(file.Lines, "mesh 'BodyA' has a weight that is not a finite number; it counts as 0."));
}

// A rig under a moved armature: Armature (node 0) holds Body (node 1, mesh 0, skin 0) and the joints Root (node 2)
// -> Arm (node 3), Arm 100 units up +Y from Root. Body has one point on Root and two on Arm.
constexpr uint32 kArmatureNode = 0;
constexpr uint32 kArmJoint = 3;

// The armature as an exporter writes a rig made in centimeters: 2 up, a quarter turn about +X, scale 0.01.
constexpr const char* kMovedArmature =
    R"("translation":[0,2,0],"rotation":[0.70710677,0,0,0.70710677],"scale":[0.01,0.01,0.01],)";

glm::mat4 MovedArmature()
{
    return Translation(0.0f, 2.0f, 0.0f) *
           glm::mat4_cast(glm::angleAxis(glm::half_pi<float>(), glm::vec3(1.0f, 0.0f, 0.0f))) *
           glm::scale(glm::mat4(1.0f), glm::vec3(0.01f));
}

// A GLB of the rig above with the binds `armBind` (Arm) and `rootBind` (Root); `armature` is the Armature node's
// transform as JSON members, empty for none.
Vector<uint8> ArmatureFile(const glm::mat4& rootBind, const glm::mat4& armBind, const std::string& armature)
{
    GlbParts parts;
    const SkinnedTriangle body{
        {glm::vec3(0.0f), glm::vec3(0.0f, 100.0f, 0.0f), glm::vec3(10.0f, 100.0f, 0.0f)}, {0u, 1u, 1u}};
    const std::string meshes = R"({"name":"Body","primitives":[{"attributes":)" + AddTriangle(parts, body) + "}]}";
    const std::string skins = AddSkin(parts, {{2, 3}, {rootBind, armBind}});
    const std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"name":"Armature",)" + armature +
        R"("children":[1,2]},{"name":"Body","mesh":0,"skin":0},{"name":"Root","children":[3]},)"
        R"({"name":"Arm","translation":[0,100,0]}],"meshes":[)" + meshes + R"(],"skins":[)" + skins +
        R"(],"accessors":[)" + parts.Accessors + R"(],"bufferViews":[)" + parts.Views +
        R"(],"buffers":[{"byteLength":)" + std::to_string(parts.Bin.size()) + "}]}";
    const std::string glb = TestFiles::BinaryGltf(json, parts.Bin);
    return Vector<uint8>(glb.begin(), glb.end());
}

// Each vertex of Body as the engine's palette draws it at the rest pose (Arm keeps its rest turn, none).
std::vector<glm::vec3> RestDrawn(const LoadedFile& file)
{
    const glm::quat noTurn(1.0f, 0.0f, 0.0f, 0.0f);
    return TestPoses::PosedSkinPositions(*file.Skeleton, *file.MeshNamed("Body"), kArmJoint, noTurn);
}

glm::vec3 BindPoint(const LoadedFile& file, size_t vertex)
{
    const float* position = file.MeshNamed("Body")->Vertices[vertex].Position;
    return glm::vec3(position[0], position[1], position[2]);
}

// The Armature node's rest transform in engine axes, as the file gives it.
glm::mat4 ArmatureOf(const LoadedFile& file)
{
    return glm::make_mat4(&file.Skeleton->RestLocalMatrix[kArmatureNode * 16u]);
}

// The model's box equals the box of `points`.
void ExpectBoxHolds(const LoadedFile& file, const std::vector<glm::vec3>& points)
{
    glm::vec3 low = points.front();
    glm::vec3 high = points.front();
    for (const glm::vec3& point : points)
    {
        low = glm::min(low, point);
        high = glm::max(high, point);
    }
    float boxMin[3];
    float boxMax[3];
    file.Asset->GetBoundingBox(boxMin, boxMax);
    ExpectNear(glm::vec3(boxMin[0], boxMin[1], boxMin[2]), low, "box minimum");
    ExpectNear(glm::vec3(boxMax[0], boxMax[1], boxMax[2]), high, "box maximum");
}

// Each joint's bind matrix in engine axes, as the skeleton holds it.
glm::mat4 InverseBindOf(const LoadedFile& file, uint32 node)
{
    return glm::make_mat4(&file.Skeleton->InverseBind[node * 16u]);
}

// Binds that hold the mesh's node (World * InverseBind = the armature A at rest): the import moves Body by A and
// the binds by inverse(A). Body draws where glTF draws it at rest and in a pose, its bind points are the drawn rest,
// the box holds them, a socket on Arm lies on Arm, and the file takes its own cooked key.
TEST(GltfSkinnedNode, AMeshUnderAMovedArmatureIsMovedWhereItsJointsDrawIt)
{
    const LoadedFile file = Load(ArmatureFile(glm::mat4(1.0f), Translation(0.0f, -100.0f, 0.0f), kMovedArmature));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* body = file.MeshNamed("Body");
    ASSERT_NE(body, nullptr);
    EXPECT_TRUE(file.Skeleton->MeshRootWorld.GetGLM() == glm::mat4(1.0f))
        << "the GPU skeleton header removes inverse(MeshRootWorld) as the processor palette does";

    const glm::mat4 armature = ArmatureOf(file);
    const std::vector<glm::vec3> drawn = RestDrawn(file);
    ASSERT_EQ(drawn.size(), 3u);
    for (size_t vertex = 0; vertex < drawn.size(); ++vertex)
        ExpectNear(drawn[vertex], BindPoint(file, vertex), "rest: drawn = bind point " + std::to_string(vertex));
    EXPECT_NEAR(drawn[1].y, 2.0f, kTolerance) << "the point on Arm: 2 up, 100 cm turned to +Z";
    EXPECT_NEAR(std::abs(drawn[1].z), 1.0f, kTolerance);
    ExpectBoxHolds(file, drawn);
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset),
              Hashing::Fnv1a64Value(UnsaltedParseOptionsHash(), kSkinPlacedAtRestSalt));

    // Arm turned a quarter about +Z: glTF draws A * T(0, 100, 0) * turn * T(0, -100, 0) * v, v the file's point.
    const std::vector<glm::vec3> posed = TestPoses::PosedSkinPositions(*file.Skeleton, *body, kArmJoint,
                                                                       kQuarterTurnAboutZ);
    const glm::mat4 armPosed = armature * Translation(0.0f, 100.0f, 0.0f) * glm::mat4_cast(kQuarterTurnAboutZ) *
                               Translation(0.0f, -100.0f, 0.0f);
    for (size_t vertex = 1; vertex < posed.size(); ++vertex)
    {
        const glm::vec4 filePoint = glm::inverse(armature) * glm::vec4(BindPoint(file, vertex), 1.0f);
        ExpectNear(posed[vertex], glm::vec3(armPosed * filePoint), "posed vertex " + std::to_string(vertex));
    }

    Animation::PoseSampleWorkspace workspace;
    std::vector<float> restWorld;
    std::vector<Mathematics::Matrix4x4> frames;
    const uint32 arm = kArmJoint;
    Animation::RestFramesOf(*file.Skeleton, std::span<const uint32>(&arm, 1u), workspace, restWorld, frames);
    ASSERT_EQ(frames.size(), 1u);
    ExpectNear(glm::vec3(frames[0].GetGLM()[3]), drawn[1], "a socket on Arm lies on the point on Arm");
}

// Binds that leave the node out (World * InverseBind = A * inverse(A), the identity to float noise): nothing moves,
// the file keeps its key, and the box holds the points where they are, not at Body's node.
TEST(GltfSkinnedNode, BindsWithoutTheNodeKeepThePointsWhereTheyAre)
{
    const glm::mat4 armature = MovedArmature();
    const LoadedFile file = Load(ArmatureFile(glm::inverse(armature),
                                              glm::inverse(armature * Translation(0.0f, 100.0f, 0.0f)),
                                              kMovedArmature));
    ASSERT_NE(file.Skeleton, nullptr);
    ASSERT_NE(file.MeshNamed("Body"), nullptr);
    const std::vector<glm::vec3> drawn = RestDrawn(file);
    ASSERT_EQ(drawn.size(), 3u);
    for (size_t vertex = 0; vertex < drawn.size(); ++vertex)
        ExpectNear(drawn[vertex], BindPoint(file, vertex), "drawn vertex " + std::to_string(vertex));
    EXPECT_EQ(BindPoint(file, 1), glm::vec3(0.0f, 100.0f, 0.0f)) << "the file's point on Arm, not moved";
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
    ExpectBoxHolds(file, drawn);
}

// A rest pose off the bind (Arm rests 50 units past its bind) gives the joints two placements: nothing moves, the
// file keeps its key, and the box is the box of the bind points.
TEST(GltfSkinnedNode, ARestPoseOffTheBindKeepsTheBindPointsAndTheirBox)
{
    const LoadedFile file = Load(ArmatureFile(glm::mat4(1.0f), Translation(0.0f, -50.0f, 0.0f), kMovedArmature));
    ASSERT_NE(file.Skeleton, nullptr);
    ASSERT_NE(file.MeshNamed("Body"), nullptr);
    const std::vector<glm::vec3> drawn = RestDrawn(file);
    ASSERT_EQ(drawn.size(), 3u);
    ExpectNear(drawn[1], glm::vec3(ArmatureOf(file) * glm::vec4(0.0f, 150.0f, 0.0f, 1.0f)), "the point on Arm");
    EXPECT_EQ(BindPoint(file, 1), glm::vec3(0.0f, 100.0f, 0.0f)) << "the file's point on Arm, not moved";
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
    ExpectBoxHolds(file, {BindPoint(file, 0), BindPoint(file, 1), BindPoint(file, 2)});
}

// An armature at identity: the points, the binds, the box and the cooked key are the ones the file gives, exactly.
TEST(GltfSkinnedNode, AnArmatureAtIdentityKeepsThePointsBindsBoxAndKeyExactly)
{
    const LoadedFile file = Load(ArmatureFile(glm::mat4(1.0f), Translation(0.0f, -100.0f, 0.0f), ""));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* body = file.MeshNamed("Body");
    ASSERT_NE(body, nullptr);
    const std::vector<glm::vec3> drawn = RestDrawn(file);
    ASSERT_EQ(drawn.size(), 3u);
    for (size_t vertex = 0; vertex < drawn.size(); ++vertex)
        EXPECT_TRUE(drawn[vertex] == BindPoint(file, vertex)) << "vertex " << vertex;
    EXPECT_TRUE(InverseBindOf(file, kArmJoint) == Translation(0.0f, -100.0f, 0.0f)) << "Arm's bind, as written";
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset), UnsaltedParseOptionsHash());
    float boxMin[3];
    float boxMax[3];
    file.Asset->GetBoundingBox(boxMin, boxMax);
    for (int axis = 0; axis < 3; ++axis)
    {
        EXPECT_EQ(boxMin[axis], body->MinBounds[axis]) << "axis " << axis;
        EXPECT_EQ(boxMax[axis], body->MaxBounds[axis]) << "axis " << axis;
    }
}

// A rest palette of `placements`, one per joint, as MatchRestPlacement reads it.
std::vector<float> RestPalette(std::initializer_list<glm::mat4> placements)
{
    std::vector<float> palette;
    for (const glm::mat4& placement : placements)
        palette.insert(palette.end(), glm::value_ptr(placement), glm::value_ptr(placement) + 16);
    return palette;
}

// One placement for every joint is a move; the identity to float noise, two placements or a flat placement is not.
TEST(GltfSkinnedNode, OnePlacementOfEveryJointIsTheRestMove)
{
    const glm::mat4 placement = MovedArmature();
    const SkinBindMatch moved = MatchRestPlacement(RestPalette({placement, placement}));
    ASSERT_EQ(moved.Fit, SkinBindFit::Rebased);
    EXPECT_TRUE(moved.Rebase.GetGLM() == placement);
    const glm::mat4 noise = placement * glm::inverse(placement);
    EXPECT_EQ(MatchRestPlacement(RestPalette({noise, glm::mat4(1.0f)})).Fit, SkinBindFit::Same);
    EXPECT_EQ(MatchRestPlacement(RestPalette({placement, glm::mat4(1.0f)})).Fit, SkinBindFit::Unexplained);
    const glm::mat4 flat = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 1.0f));
    EXPECT_EQ(MatchRestPlacement(RestPalette({flat, flat})).Fit, SkinBindFit::Unexplained);
}

// One triangle facing +Z by its winding and its normal, with a tangent along +X and an own-vertex level.
Mesh FacingTriangle()
{
    Mesh mesh;
    const std::array<glm::vec3, 3> positions{glm::vec3(0.0f), glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f)};
    for (const glm::vec3& position : positions)
    {
        Vertex& vertex = mesh.Vertices.emplace_back();
        vertex.Position[0] = position.x;
        vertex.Position[1] = position.y;
        vertex.Position[2] = position.z;
        vertex.Normal[2] = 1.0f;
        vertex.Tangent[0] = 1.0f;
    }
    mesh.Indices = {0u, 1u, 2u};
    mesh.ExtraLODs.push_back({0u, 1u, 2u});
    mesh.ExtraLODVertices.push_back(Vector<Vertex>(mesh.Vertices.begin(), mesh.Vertices.end()));
    return mesh;
}

// The face normal that the winding of `indices` gives over `vertices`.
glm::vec3 WindingNormal(const Vector<Vertex>& vertices, const Vector<uint32>& indices)
{
    const auto at = [&](size_t corner)
    {
        const float* position = vertices[indices[corner]].Position;
        return glm::vec3(position[0], position[1], position[2]);
    };
    return glm::normalize(glm::cross(at(1) - at(0), at(2) - at(0)));
}

// A mirror about X keeps every level facing out: the winding turns with the points, the normal follows the mirror
// (not its negation), and the tangent's handedness turns.
TEST(GltfSkinnedNode, AMirroredMoveTurnsTheWindingAndKeepsFacesOutward)
{
    Mesh mesh = FacingTriangle();
    const glm::mat4 mirror = glm::rotate(glm::mat4(1.0f), 0.5f, glm::vec3(0.0f, 0.0f, 1.0f)) *
                             glm::scale(glm::mat4(1.0f), glm::vec3(-2.0f, 2.0f, 2.0f));
    RebaseSkinnedMesh(mesh, Mathematics::Matrix4x4(mirror));

    const Vertex& moved = mesh.Vertices[1];
    ExpectNear(glm::vec3(moved.Position[0], moved.Position[1], moved.Position[2]),
               glm::vec3(mirror * glm::vec4(1.0f, 0.0f, 0.0f, 1.0f)), "position");
    const glm::vec3 normal(moved.Normal[0], moved.Normal[1], moved.Normal[2]);
    ExpectNear(normal, glm::vec3(0.0f, 0.0f, 1.0f), "normal: the mirror keeps +Z");
    ExpectNear(WindingNormal(mesh.Vertices, mesh.Indices), normal, "LOD 0 winding faces the normal");
    ExpectNear(WindingNormal(mesh.ExtraLODVertices[0], mesh.ExtraLODs[0]), normal, "LOD 1 winding faces the normal");
    EXPECT_EQ(moved.Tangent[3], -1.0f) << "handedness";
    ExpectNear(glm::vec3(moved.Tangent[0], moved.Tangent[1], moved.Tangent[2]),
               glm::normalize(glm::vec3(mirror * glm::vec4(1.0f, 0.0f, 0.0f, 0.0f))), "tangent");
}

// A stretch takes normals by its inverse transpose and tangents by itself, each back to unit length, and a normal
// delta by its vertex's move and factor, so normal + delta keeps its direction.
TEST(GltfSkinnedNode, AStretchTakesNormalsByTheInverseTranspose)
{
    Mesh mesh = FacingTriangle();
    const glm::vec3 slanted = glm::normalize(glm::vec3(1.0f, 1.0f, 0.0f));
    for (Vertex& vertex : mesh.Vertices)
    {
        std::copy_n(glm::value_ptr(slanted), 3, vertex.Normal);
        std::copy_n(glm::value_ptr(slanted), 3, vertex.Tangent);
    }
    mesh.MorphTargets.push_back({"Smile", {0u}, {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {}});
    const glm::mat4 stretch = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
    RebaseSkinnedMesh(mesh, Mathematics::Matrix4x4(stretch));

    const Vertex& moved = mesh.Vertices[0];
    const glm::vec3 normal(moved.Normal[0], moved.Normal[1], moved.Normal[2]);
    ExpectNear(normal, glm::normalize(glm::vec3(1.0f, 0.5f, 0.0f)), "normal by the inverse transpose");
    ExpectNear(glm::vec3(moved.Tangent[0], moved.Tangent[1], moved.Tangent[2]),
               glm::normalize(glm::vec3(1.0f, 2.0f, 0.0f)), "tangent by the stretch");
    EXPECT_EQ(moved.Tangent[3], 1.0f) << "handedness";
    const MorphTarget& smile = mesh.MorphTargets[0];
    ExpectNear(glm::vec3(smile.PositionDeltas[0], smile.PositionDeltas[1], smile.PositionDeltas[2]),
               glm::vec3(0.0f, 2.0f, 0.0f), "position delta");
    const glm::vec3 morphed = normal + glm::vec3(smile.NormalDeltas[0], smile.NormalDeltas[1], smile.NormalDeltas[2]);
    const glm::vec3 fileMorphed = slanted + glm::vec3(0.0f, 1.0f, 0.0f);
    ExpectNear(glm::normalize(morphed), glm::normalize(glm::vec3(fileMorphed.x, 0.5f * fileMorphed.y, 0.0f)),
               "the file's morphed normal by the inverse transpose");
}

// The rig of ArmatureFile under `armature` (JSON members, empty for none), Body bound at rest. With `secondSkin`,
// BodyB lies 5 units along -X of Body on a skin whose binds are skin 0's times a move 5 units along +X, so it draws
// where Body draws. With `faceShape`, a face shape of Body lifts its point on Arm by 10 units.
Vector<uint8> ArmaturePartsFile(const std::string& armature, bool secondSkin, bool faceShape)
{
    GlbParts parts;
    const std::array<glm::vec3, 3> points{glm::vec3(0.0f), glm::vec3(0.0f, 100.0f, 0.0f),
                                          glm::vec3(10.0f, 100.0f, 0.0f)};
    const std::array<uint16_t, 3> joints{0u, 1u, 1u};
    std::string targets;
    if (faceShape)
    {
        const std::array<glm::vec3, 3> lift{glm::vec3(0.0f), glm::vec3(0.0f, 10.0f, 0.0f), glm::vec3(0.0f)};
        targets = R"(,"targets":[{"POSITION":)" + std::to_string(AddPositions(parts, lift)) + "}]";
    }
    std::string meshes =
        R"({"name":"Body","primitives":[{"attributes":)" + AddTriangle(parts, {points, joints}) + targets + "}]}";
    const glm::mat4 armBind = Translation(0.0f, -100.0f, 0.0f);
    std::string skins = AddSkin(parts, {{2, 3}, {glm::mat4(1.0f), armBind}});
    std::string children = "[1,2]";
    std::string bodyB;
    if (secondSkin)
    {
        std::array<glm::vec3, 3> pointsB = points;
        for (glm::vec3& point : pointsB)
            point.x -= 5.0f;
        const glm::mat4 moveB = Translation(5.0f, 0.0f, 0.0f);
        meshes += R"(,{"name":"BodyB","primitives":[{"attributes":)" + AddTriangle(parts, {pointsB, joints}) + "}]}";
        skins += "," + AddSkin(parts, {{2, 3}, {moveB, armBind * moveB}});
        children = "[1,2,4]";
        bodyB = R"(,{"name":"BodyB","mesh":1,"skin":1})";
    }
    const std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"name":"Armature",)" + armature +
        R"("children":)" + children + R"(},{"name":"Body","mesh":0,"skin":0},{"name":"Root","children":[3]},)"
        R"({"name":"Arm","translation":[0,100,0]})" + bodyB + R"(],"meshes":[)" + meshes + R"(],"skins":[)" + skins +
        R"(],"accessors":[)" + parts.Accessors + R"(],"bufferViews":[)" + parts.Views +
        R"(],"buffers":[{"byteLength":)" + std::to_string(parts.Bin.size()) + "}]}";
    const std::string glb = TestFiles::BinaryGltf(json, parts.Bin);
    return Vector<uint8>(glb.begin(), glb.end());
}

glm::vec3 PositionOf(const Vertex& vertex)
{
    return glm::vec3(vertex.Position[0], vertex.Position[1], vertex.Position[2]);
}

// A second skin under the moved armature goes into the first skin's bind, then to the rest placement with Body: it
// draws where Body draws at rest and posed, its bind points are the drawn rest, and the box holds them.
TEST(GltfSkinnedNode, ASecondSkinUnderAMovedArmatureMovesWithTheFirst)
{
    const LoadedFile file = Load(ArmaturePartsFile(kMovedArmature, true, false));
    ASSERT_NE(file.Skeleton, nullptr);
    const Mesh* body = file.MeshNamed("Body");
    const Mesh* bodyB = file.MeshNamed("BodyB");
    ASSERT_NE(body, nullptr);
    ASSERT_NE(bodyB, nullptr);
    const glm::quat noTurn(1.0f, 0.0f, 0.0f, 0.0f);
    const auto drawn = [&](const Mesh& mesh, const glm::quat& turn)
    { return TestPoses::PosedSkinPositions(*file.Skeleton, mesh, kArmJoint, turn); };
    const std::vector<glm::vec3> restA = drawn(*body, noTurn);
    const std::vector<glm::vec3> restB = drawn(*bodyB, noTurn);
    const std::vector<glm::vec3> posedA = drawn(*body, kQuarterTurnAboutZ);
    const std::vector<glm::vec3> posedB = drawn(*bodyB, kQuarterTurnAboutZ);
    ASSERT_EQ(restA.size(), 3u);
    ASSERT_EQ(restB.size(), 3u);
    ASSERT_EQ(posedA.size(), 3u);
    ASSERT_EQ(posedB.size(), 3u);
    EXPECT_NEAR(restA[1].y, 2.0f, kTolerance) << "premise: Body's point on Arm is moved under the armature";
    for (size_t vertex = 0; vertex < 3; ++vertex)
    {
        const std::string which = " " + std::to_string(vertex);
        ExpectNear(restB[vertex], PositionOf(bodyB->Vertices[vertex]), "rest: BodyB drawn = its bind point" + which);
        ExpectNear(restB[vertex], restA[vertex], "rest: BodyB on Body" + which);
        ExpectNear(posedB[vertex], posedA[vertex], "posed: BodyB on Body" + which);
    }
    ExpectBoxHolds(file, restB);
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(*file.Asset),
              Hashing::Fnv1a64Value(Hashing::Fnv1a64Value(UnsaltedParseOptionsHash(), kSkinBindsRebasedSalt),
                                    kSkinPlacedAtRestSalt));
}

// A face shape of Body under the moved armature moves with Body: the shaped point lies where the armature puts the
// file's shaped point.
TEST(GltfSkinnedNode, AFaceShapeUnderAMovedArmatureMovesWithItsMesh)
{
    const LoadedFile moved = Load(ArmaturePartsFile(kMovedArmature, false, true));
    const LoadedFile atIdentity = Load(ArmaturePartsFile("", false, true));
    ASSERT_NE(moved.Skeleton, nullptr);
    ASSERT_NE(atIdentity.Skeleton, nullptr);
    const Mesh* body = moved.MeshNamed("Body");
    const Mesh* fileBody = atIdentity.MeshNamed("Body");
    ASSERT_NE(body, nullptr);
    ASSERT_NE(fileBody, nullptr);
    ASSERT_EQ(body->MorphTargets.size(), 1u);
    ASSERT_EQ(fileBody->MorphTargets.size(), 1u);
    const MorphTarget& shape = body->MorphTargets[0];
    const MorphTarget& fileShape = fileBody->MorphTargets[0];
    ASSERT_FALSE(shape.VertexIndices.empty()) << "premise: the face shape moves a point";
    ASSERT_EQ(shape.VertexIndices.size(), fileShape.VertexIndices.size());
    ASSERT_EQ(shape.PositionDeltas.size(), fileShape.PositionDeltas.size());
    const glm::mat4 armature = ArmatureOf(moved);
    for (size_t listed = 0; listed < shape.VertexIndices.size(); ++listed)
    {
        const uint32 vertex = shape.VertexIndices[listed];
        ASSERT_EQ(vertex, fileShape.VertexIndices[listed]);
        const glm::vec3 delta = glm::make_vec3(&shape.PositionDeltas[listed * 3u]);
        const glm::vec3 fileDelta = glm::make_vec3(&fileShape.PositionDeltas[listed * 3u]);
        const glm::vec3 fileShaped = PositionOf(fileBody->Vertices[vertex]) + fileDelta;
        ExpectNear(PositionOf(body->Vertices[vertex]) + delta, glm::vec3(armature * glm::vec4(fileShaped, 1.0f)),
                   "shaped vertex " + std::to_string(vertex));
    }
}

} // namespace
} // namespace GameEngine
