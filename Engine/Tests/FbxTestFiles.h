#pragma once

// FBX 7.5 text files for tests: a skinned humanoid and a walking humanoid written from one bone table, and a closed
// cube with a chosen axis system, read the way the model loader reads a file. Positions are in meters in the file's
// right-handed frame: +Y up, the character faces +Z, and its left side is at +X.

#include "MeshWindingSummary.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace GameEngine::TestFiles
{

// The two bone-name conventions of the written humanoids.
enum class FbxBoneNaming
{
    Canonical, // "LeftUpperArm", "Spine", "Chest"
    Clavicle   // "Shoulder_L", "Spine_01", "Clavicle_L"
};

// One bone of the written humanoid: its two names, its parent row (-1 for the scene root), its offset from the
// parent at rest in meters, and whether an A-pose turns that offset down.
struct FbxHumanoidBone
{
    const char* CanonicalName;
    const char* ClavicleName;
    int Parent;
    Mathematics::Vector3 Offset;
    bool DropsInAPose;
};

inline constexpr int kFbxHips = 0;
inline constexpr int kFbxSpine = 1;
inline constexpr int kFbxLeftShoulder = 6;
inline constexpr int kFbxLeftUpperLeg = 14;

// 22 bones: the 15 that the humanoid name match needs, plus chest, upper chest, neck, both shoulders and both toes.
inline const std::array<FbxHumanoidBone, 22>& FbxHumanoidBones()
{
    using Mathematics::Vector3;
    static const std::array<FbxHumanoidBone, 22> kBones = {{
        {"Hips", "Hips", -1, Vector3(0.0f, 1.0f, 0.0f), false},
        {"Spine", "Spine_01", 0, Vector3(0.0f, 0.10f, 0.0f), false},
        {"Chest", "Spine_02", 1, Vector3(0.0f, 0.18f, 0.0f), false},
        {"UpperChest", "Spine_03", 2, Vector3(0.0f, 0.12f, 0.0f), false},
        {"Neck", "Neck", 3, Vector3(0.0f, 0.15f, 0.0f), false},
        {"Head", "Head", 4, Vector3(0.0f, 0.10f, 0.0f), false},
        {"LeftShoulder", "Clavicle_L", 3, Vector3(0.05f, 0.10f, 0.0f), false},
        {"LeftUpperArm", "Shoulder_L", 6, Vector3(0.13f, 0.0f, 0.0f), false},
        {"LeftLowerArm", "Elbow_L", 7, Vector3(0.28f, 0.0f, 0.0f), true},
        {"LeftHand", "Hand_L", 8, Vector3(0.27f, 0.0f, 0.0f), true},
        {"RightShoulder", "Clavicle_R", 3, Vector3(-0.05f, 0.10f, 0.0f), false},
        {"RightUpperArm", "Shoulder_R", 10, Vector3(-0.13f, 0.0f, 0.0f), false},
        {"RightLowerArm", "Elbow_R", 11, Vector3(-0.28f, 0.0f, 0.0f), true},
        {"RightHand", "Hand_R", 12, Vector3(-0.27f, 0.0f, 0.0f), true},
        {"LeftUpperLeg", "UpperLeg_L", 0, Vector3(0.10f, 0.0f, 0.0f), false},
        {"LeftLowerLeg", "LowerLeg_L", 14, Vector3(0.0f, -0.45f, 0.0f), false},
        {"LeftFoot", "Ankle_L", 15, Vector3(0.0f, -0.45f, 0.0f), false},
        {"LeftToes", "Ball_L", 16, Vector3(0.0f, -0.05f, 0.10f), false},
        {"RightUpperLeg", "UpperLeg_R", 0, Vector3(-0.10f, 0.0f, 0.0f), false},
        {"RightLowerLeg", "LowerLeg_R", 18, Vector3(0.0f, -0.45f, 0.0f), false},
        {"RightFoot", "Ankle_R", 19, Vector3(0.0f, -0.45f, 0.0f), false},
        {"RightToes", "Ball_R", 20, Vector3(0.0f, -0.05f, 0.10f), false},
    }};
    return kBones;
}

// How a written humanoid differs from another: its names, its rest pose, its unit and a turn baked into its hip.
struct FbxHumanoid
{
    FbxBoneNaming Naming = FbxBoneNaming::Canonical;
    float ArmDropDegrees = 0.0f; // 0 is a T-pose; above 30 the rig import reads an A-pose
    float MetersPerUnit = 0.01f; // 0.01 for centimeters, 1 for meters
    float HipTiltDegrees = 0.0f; // the hip's rest turn about X; the hip's children turn back by the same angle
};

// The skinned target: clavicle names, T-pose, centimeters, no hip turn.
inline constexpr FbxHumanoid kFbxTargetHumanoid{FbxBoneNaming::Clavicle, 0.0f, 0.01f, 0.0f};
// The walking source: canonical names, A-pose, meters, a hip turned 90 degrees about X.
inline constexpr FbxHumanoid kFbxSourceHumanoid{FbxBoneNaming::Canonical, 45.0f, 1.0f, 90.0f};

// The walk: one stack of kFbxWalkSeconds. Each swing goes from rest to its peak at half the length and back.
inline constexpr float kFbxWalkSeconds = 1.0f;
inline constexpr float kFbxWalkShoulderSwingDegrees = 40.0f; // LeftShoulder about Z
inline constexpr float kFbxWalkUpperLegSwingDegrees = 30.0f; // LeftUpperLeg about X
inline constexpr float kFbxWalkSpineSwingDegrees = 15.0f;    // Spine about X
inline constexpr float kFbxWalkStrideMeters = 0.5f;          // Hips along +Z over the whole walk

inline const char* FbxHumanoidBoneName(FbxBoneNaming naming, int bone)
{
    const FbxHumanoidBone& row = FbxHumanoidBones()[static_cast<std::size_t>(bone)];
    return naming == FbxBoneNaming::Canonical ? row.CanonicalName : row.ClavicleName;
}

// The bone's offset from its parent at rest, in meters: an A-pose turns the lower arm and the hand down.
inline Mathematics::Vector3 FbxHumanoidRestOffset(const FbxHumanoid& humanoid, int bone)
{
    const FbxHumanoidBone& row = FbxHumanoidBones()[static_cast<std::size_t>(bone)];
    if (!row.DropsInAPose)
        return row.Offset;
    const float drop = Mathematics::ToRadians(humanoid.ArmDropDegrees);
    return Mathematics::Vector3(row.Offset.x * std::cos(drop), -std::fabs(row.Offset.x) * std::sin(drop), 0.0f);
}

// The bone's rest position in meters: the sum of the offsets up its parent chain. The hip turn changes no position.
inline Mathematics::Vector3 FbxHumanoidRestPosition(const FbxHumanoid& humanoid, int bone)
{
    Mathematics::Vector3 position(0.0f, 0.0f, 0.0f);
    for (int at = bone; at >= 0; at = FbxHumanoidBones()[static_cast<std::size_t>(at)].Parent)
        position = position + FbxHumanoidRestOffset(humanoid, at);
    return position;
}

namespace FbxText
{

inline constexpr long long kTicksPerSecond = 46186158000LL;
inline constexpr long long kBoneModelId = 1000;
inline constexpr long long kMeshModelId = 3000;
inline constexpr long long kSkinId = 4000;
inline constexpr long long kClusterId = 4100;
inline constexpr long long kStackId = 5000;
inline constexpr long long kCurveNodeId = 5100;
inline constexpr float kTriangleSide = 0.02f; // meters
inline constexpr float kParentShare = 0.25f;  // the weight that a bone's third corner gives to the parent bone

inline long long BoneModelId(int bone)
{
    return kBoneModelId + 2LL * bone;
}

inline std::string Header(const FbxHumanoid& humanoid)
{
    return std::format("; FBX 7.5.0 project file\n"
                       "FBXHeaderExtension:  {{\n\tFBXHeaderVersion: 1003\n\tFBXVersion: 7500\n}}\n"
                       "GlobalSettings:  {{\n\tVersion: 1000\n\tProperties70:  {{\n"
                       "\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\",1\n"
                       "\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n"
                       "\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\",2\n"
                       "\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\",1\n"
                       "\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n"
                       "\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n"
                       "\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",{0}\n"
                       "\t\tP: \"OriginalUnitScaleFactor\", \"double\", \"Number\", \"\",{0}\n"
                       "\t\tP: \"TimeMode\", \"enum\", \"\", \"\",6\n"
                       "\t}}\n}}\n",
                       humanoid.MetersPerUnit * 100.0f);
}

// The bone's rest turn about X in degrees: the hip turns by the tilt and its children turn back.
inline float RestTiltDegrees(const FbxHumanoid& humanoid, int bone)
{
    if (bone == kFbxHips)
        return humanoid.HipTiltDegrees;
    if (FbxHumanoidBones()[static_cast<std::size_t>(bone)].Parent == kFbxHips)
        return -humanoid.HipTiltDegrees;
    return 0.0f;
}

// The bone's local translation in file units: the offset seen from the parent's frame. Only the hip's frame is
// turned in the world; its children turn back to the world's axes.
inline Mathematics::Vector3 LocalTranslation(const FbxHumanoid& humanoid, int bone)
{
    const Mathematics::Vector3 offset = FbxHumanoidRestOffset(humanoid, bone) * (1.0f / humanoid.MetersPerUnit);
    if (FbxHumanoidBones()[static_cast<std::size_t>(bone)].Parent != kFbxHips)
        return offset;
    const float turn = Mathematics::ToRadians(-humanoid.HipTiltDegrees);
    return Mathematics::Vector3(offset.x, offset.y * std::cos(turn) - offset.z * std::sin(turn),
                                offset.y * std::sin(turn) + offset.z * std::cos(turn));
}

inline void AppendBones(std::string& objects, std::string& connections, const FbxHumanoid& humanoid)
{
    for (int bone = 0; bone < static_cast<int>(FbxHumanoidBones().size()); ++bone)
    {
        const long long model = BoneModelId(bone);
        const Mathematics::Vector3 translation = LocalTranslation(humanoid, bone);
        objects += std::format("\tNodeAttribute: {}, \"NodeAttribute::\", \"LimbNode\" {{\n\t\tTypeFlags: \"Skeleton\"\n\t}}\n"
                               "\tModel: {}, \"Model::{}\", \"LimbNode\" {{\n\t\tVersion: 232\n\t\tProperties70:  {{\n"
                               "\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",{},{},{}\n"
                               "\t\t\tP: \"Lcl Rotation\", \"Lcl Rotation\", \"\", \"A\",{},0,0\n"
                               "\t\t}}\n\t}}\n",
                               model + 1, model, FbxHumanoidBoneName(humanoid.Naming, bone), translation.x, translation.y, translation.z,
                               RestTiltDegrees(humanoid, bone));
        const int parent = FbxHumanoidBones()[static_cast<std::size_t>(bone)].Parent;
        connections += std::format("\tC: \"OO\",{},{}\n\tC: \"OO\",{},{}\n", model, parent < 0 ? 0 : BoneModelId(parent),
                                   model + 1, model);
    }
}

inline std::string ListText(const std::string& values, std::size_t count)
{
    return std::format("*{} {{\n\t\t\ta: {}\n\t\t}}", count, values);
}

// One triangle for each bone at its rest position. Corners 0 and 1 follow the bone; corner 2 gives kParentShare of
// its weight to the parent bone. Each cluster's TransformLink is its bone's rest world, and its Transform maps the
// mesh (at the origin) into that bone: the inverse of the link.
inline void AppendSkin(std::string& objects, std::string& connections, const FbxHumanoid& humanoid)
{
    const auto& bones = FbxHumanoidBones();
    std::string vertices;
    std::string polygons;
    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
    {
        const Mathematics::Vector3 position = FbxHumanoidRestPosition(humanoid, bone) * (1.0f / humanoid.MetersPerUnit);
        const float side = kTriangleSide / humanoid.MetersPerUnit;
        vertices += std::format("{}{},{},{},{},{},{},{},{},{}", bone == 0 ? "" : ",", position.x, position.y, position.z,
                                position.x + side, position.y, position.z, position.x, position.y,
                                position.z + side);
        polygons += std::format("{}{},{},{}", bone == 0 ? "" : ",", 3 * bone, 3 * bone + 1, -(3 * bone + 2) - 1);
    }
    objects += std::format("\tGeometry: {}, \"Geometry::Body\", \"Mesh\" {{\n\t\tVertices: {}\n"
                           "\t\tPolygonVertexIndex: {}\n\t\tGeometryVersion: 124\n\t}}\n"
                           "\tModel: {}, \"Model::Body\", \"Mesh\" {{\n\t\tVersion: 232\n\t}}\n"
                           "\tDeformer: {}, \"Deformer::Skin\", \"Skin\" {{\n\t\tVersion: 101\n\t}}\n",
                           kMeshModelId + 1, ListText(vertices, bones.size() * 9u), ListText(polygons, bones.size() * 3u),
                           kMeshModelId, kSkinId);
    connections += std::format("\tC: \"OO\",{},0\n\tC: \"OO\",{},{}\n\tC: \"OO\",{},{}\n", kMeshModelId,
                               kMeshModelId + 1, kMeshModelId, kSkinId, kMeshModelId + 1);

    for (int bone = 0; bone < static_cast<int>(bones.size()); ++bone)
    {
        const bool hasParent = bones[static_cast<std::size_t>(bone)].Parent >= 0;
        std::string indexes = std::format("{},{},{}", 3 * bone, 3 * bone + 1, 3 * bone + 2);
        std::string weights = std::format("1,1,{}", hasParent ? 1.0f - kParentShare : 1.0f);
        std::size_t count = 3;
        for (int child = 0; child < static_cast<int>(bones.size()); ++child)
        {
            if (bones[static_cast<std::size_t>(child)].Parent != bone)
                continue;
            indexes += std::format(",{}", 3 * child + 2);
            weights += std::format(",{}", kParentShare);
            ++count;
        }
        const Mathematics::Vector3 position = FbxHumanoidRestPosition(humanoid, bone) * (1.0f / humanoid.MetersPerUnit);
        const float tilt = Mathematics::ToRadians(bone == kFbxHips ? humanoid.HipTiltDegrees : 0.0f);
        const float cosine = std::cos(tilt);
        const float sine = std::sin(tilt);
        const std::string link = std::format("1,0,0,0,0,{},{},0,0,{},{},0,{},{},{},1", cosine, sine, -sine, cosine,
                                             position.x, position.y, position.z);
        const std::string meshToBone =
            std::format("1,0,0,0,0,{},{},0,0,{},{},0,{},{},{},1", cosine, -sine, sine, cosine, -position.x,
                        -(cosine * position.y + sine * position.z), sine * position.y - cosine * position.z);
        objects += std::format("\tDeformer: {}, \"SubDeformer::{}\", \"Cluster\" {{\n\t\tVersion: 100\n"
                               "\t\tIndexes: {}\n\t\tWeights: {}\n"
                               "\t\tTransform: {}\n\t\tTransformLink: {}\n\t}}\n",
                               kClusterId + bone, FbxHumanoidBoneName(humanoid.Naming, bone), ListText(indexes, count),
                               ListText(weights, count), ListText(meshToBone, 16u), ListText(link, 16u));
        connections += std::format("\tC: \"OO\",{},{}\n\tC: \"OO\",{},{}\n", kClusterId + bone, kSkinId,
                                   BoneModelId(bone), kClusterId + bone);
    }
}

// One curve of three keys: rest at 0, rest + peak at half the walk, and `endValue` at the end.
inline void AppendCurve(std::string& objects, std::string& connections, long long& nextId, long long curveNode,
                        char axis, float rest, float peak, float endValue)
{
    const long long curve = nextId++;
    const long long half = kTicksPerSecond / 2;
    const long long end = static_cast<long long>(kFbxWalkSeconds) * kTicksPerSecond;
    objects += std::format("\tAnimationCurve: {}, \"AnimCurve::\", \"\" {{\n\t\tDefault: {}\n\t\tKeyVer: 4000\n"
                           "\t\tKeyTime: *3 {{ a: 0,{},{} }}\n\t\tKeyValueFloat: *3 {{ a: {},{},{} }}\n"
                           "\t\tKeyAttrFlags: *1 {{ a: 24840 }}\n\t\tKeyAttrDataFloat: *4 {{ a: 0,0,0,0 }}\n"
                           "\t\tKeyAttrRefCount: *1 {{ a: 3 }}\n\t}}\n",
                           curve, rest, half, end, rest, rest + peak, endValue);
    connections += std::format("\tC: \"OP\",{},{}, \"d|{}\"\n", curve, curveNode, axis);
}

inline long long AppendCurveNode(std::string& objects, std::string& connections, long long& nextId, int bone,
                                 const char* property, const char* shortName, const Mathematics::Vector3& rest)
{
    const long long node = nextId++;
    objects += std::format("\tAnimationCurveNode: {}, \"AnimCurveNode::{}\", \"\" {{\n\t\tProperties70:  {{\n"
                           "\t\t\tP: \"d|X\", \"Number\", \"\", \"A\",{}\n\t\t\tP: \"d|Y\", \"Number\", \"\", \"A\",{}\n"
                           "\t\t\tP: \"d|Z\", \"Number\", \"\", \"A\",{}\n\t\t}}\n\t}}\n",
                           node, shortName, rest.x, rest.y, rest.z);
    connections += std::format("\tC: \"OO\",{},{}\n\tC: \"OP\",{},{}, \"{}\"\n", node, kStackId + 1, node,
                               BoneModelId(bone), property);
    return node;
}

inline void AppendWalk(std::string& objects, std::string& connections, const FbxHumanoid& humanoid)
{
    const long long end = static_cast<long long>(kFbxWalkSeconds) * kTicksPerSecond;
    objects += std::format("\tAnimationStack: {0}, \"AnimStack::Walk\", \"\" {{\n\t\tProperties70:  {{\n"
                           "\t\t\tP: \"LocalStart\", \"KTime\", \"Time\", \"\",0\n"
                           "\t\t\tP: \"LocalStop\", \"KTime\", \"Time\", \"\",{1}\n"
                           "\t\t\tP: \"ReferenceStart\", \"KTime\", \"Time\", \"\",0\n"
                           "\t\t\tP: \"ReferenceStop\", \"KTime\", \"Time\", \"\",{1}\n\t\t}}\n\t}}\n"
                           "\tAnimationLayer: {2}, \"AnimLayer::Walk\", \"\" {{\n\t}}\n",
                           kStackId, end, kStackId + 1);
    connections += std::format("\tC: \"OO\",{},{}\n", kStackId + 1, kStackId);

    long long nextId = kCurveNodeId;
    struct Swing
    {
        int Bone;
        char Axis;
        float PeakDegrees;
    };
    const Swing swings[] = {{kFbxLeftShoulder, 'Z', kFbxWalkShoulderSwingDegrees},
                            {kFbxLeftUpperLeg, 'X', kFbxWalkUpperLegSwingDegrees},
                            {kFbxSpine, 'X', kFbxWalkSpineSwingDegrees}};
    for (const Swing& swing : swings)
    {
        const float rest = RestTiltDegrees(humanoid, swing.Bone);
        const Mathematics::Vector3 restRotation(rest, 0.0f, 0.0f);
        const long long node =
            AppendCurveNode(objects, connections, nextId, swing.Bone, "Lcl Rotation", "R", restRotation);
        const float axisRest = swing.Axis == 'X' ? rest : 0.0f;
        AppendCurve(objects, connections, nextId, node, swing.Axis, axisRest, swing.PeakDegrees, axisRest);
    }
    const Mathematics::Vector3 hips = LocalTranslation(humanoid, kFbxHips);
    const long long hipNode = AppendCurveNode(objects, connections, nextId, kFbxHips, "Lcl Translation", "T", hips);
    const float stride = kFbxWalkStrideMeters / humanoid.MetersPerUnit;
    AppendCurve(objects, connections, nextId, hipNode, 'Z', hips.z, 0.5f * stride, hips.z + stride);
}

inline Vector<uint8> Bytes(const std::string& text)
{
    Vector<uint8> bytes(text.size());
    std::memcpy(bytes.data(), text.data(), text.size());
    return bytes;
}

inline Vector<uint8> Document(const FbxHumanoid& humanoid, bool skinned, bool walking)
{
    std::string objects;
    std::string connections;
    AppendBones(objects, connections, humanoid);
    if (skinned)
        AppendSkin(objects, connections, humanoid);
    if (walking)
        AppendWalk(objects, connections, humanoid);
    return Bytes(Header(humanoid) + "Objects:  {\n" + objects + "}\nConnections:  {\n" + connections + "}\n");
}

} // namespace FbxText

// The humanoid's skeleton and one mesh skinned to every bone, with no animation.
inline Vector<uint8> SkinnedHumanoidFbx(const FbxHumanoid& humanoid)
{
    return FbxText::Document(humanoid, true, false);
}

// The humanoid's skeleton and one stack "Walk" (the kFbxWalk constants), with no mesh.
inline Vector<uint8> WalkingHumanoidFbx(const FbxHumanoid& humanoid)
{
    return FbxText::Document(humanoid, false, true);
}

// Six counter-clockwise quad faces of [-1, +1]^3 in right-handed source coordinates with explicit
// outward normals, in centimeters, with no skin and no animation.
inline Vector<uint8> ClosedUnitCubeFbxAscii(int upAxis, int upSign, int frontAxis, int frontSign, int coordAxis,
                                            int coordSign)
{
    using GameEngine::Mathematics::Vector3;
    const std::array<GameEngine::TestUtils::UnitCubeFace, 6> faces = GameEngine::TestUtils::RightHandedUnitCubeFaces();

    std::ostringstream vertices;
    std::ostringstream polygonIndices;
    std::ostringstream normals;
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
    {
        const GameEngine::TestUtils::UnitCubeFace& face = faces[faceIndex];
        const int baseVertex = static_cast<int>(faceIndex * 4u);
        for (size_t cornerIndex = 0; cornerIndex < face.Corners.size(); ++cornerIndex)
        {
            const Vector3& corner = face.Corners[cornerIndex];
            if (faceIndex > 0u || cornerIndex > 0u)
            {
                vertices << ',';
                normals << ',';
                polygonIndices << ',';
            }
            vertices << corner.x << ',' << corner.y << ',' << corner.z;
            normals << face.Normal.x << ',' << face.Normal.y << ',' << face.Normal.z;
            const int vertexIndex = baseVertex + static_cast<int>(cornerIndex);
            polygonIndices << (cornerIndex == 3u ? -(vertexIndex + 1) : vertexIndex);
        }
    }

    std::ostringstream document;
    document << "; FBX 7.5.0 project file\n"
             << "FBXHeaderExtension:  {\n"
             << "\tFBXHeaderVersion: 1003\n"
             << "\tFBXVersion: 7500\n"
             << "}\n"
             << "GlobalSettings:  {\n"
             << "\tVersion: 1000\n"
             << "\tProperties70:  {\n"
             << "\t\tP: \"UpAxis\", \"int\", \"Integer\", \"\"," << upAxis << "\n"
             << "\t\tP: \"UpAxisSign\", \"int\", \"Integer\", \"\"," << upSign << "\n"
             << "\t\tP: \"FrontAxis\", \"int\", \"Integer\", \"\"," << frontAxis << "\n"
             << "\t\tP: \"FrontAxisSign\", \"int\", \"Integer\", \"\"," << frontSign << "\n"
             << "\t\tP: \"CoordAxis\", \"int\", \"Integer\", \"\"," << coordAxis << "\n"
             << "\t\tP: \"CoordAxisSign\", \"int\", \"Integer\", \"\"," << coordSign << "\n"
             << "\t\tP: \"UnitScaleFactor\", \"double\", \"Number\", \"\",100\n"
             << "\t\tP: \"OriginalUnitScaleFactor\", \"double\", \"Number\", \"\",100\n"
             << "\t}\n"
             << "}\n"
             << "Objects:  {\n"
             << "\tGeometry: 3000, \"Geometry::UnitCube\", \"Mesh\" {\n"
             << "\t\tVertices: *72 {\n"
             << "\t\t\ta: " << vertices.str() << "\n"
             << "\t\t}\n"
             << "\t\tPolygonVertexIndex: *24 {\n"
             << "\t\t\ta: " << polygonIndices.str() << "\n"
             << "\t\t}\n"
             << "\t\tGeometryVersion: 124\n"
             << "\t\tLayerElementNormal: 0 {\n"
             << "\t\t\tVersion: 102\n"
             << "\t\t\tName: \"\"\n"
             << "\t\t\tMappingInformationType: \"ByPolygonVertex\"\n"
             << "\t\t\tReferenceInformationType: \"Direct\"\n"
             << "\t\t\tNormals: *72 {\n"
             << "\t\t\t\ta: " << normals.str() << "\n"
             << "\t\t\t}\n"
             << "\t\t}\n"
             << "\t\tLayer: 0 {\n"
             << "\t\t\tVersion: 100\n"
             << "\t\t\tLayerElement:  {\n"
             << "\t\t\t\tType: \"LayerElementNormal\"\n"
             << "\t\t\t\tTypedIndex: 0\n"
             << "\t\t\t}\n"
             << "\t\t}\n"
             << "\t}\n"
             << "\tModel: 2000, \"Model::UnitCube\", \"Mesh\" {\n"
             << "\t\tVersion: 232\n"
             << "\t}\n"
             << "}\n"
             << "Connections:  {\n"
             << "\tC: \"OO\",2000,0\n"
             << "\tC: \"OO\",3000,2000\n"
             << "}\n";
    return FbxText::Bytes(document.str());
}

// Writes `bytes` to `path`; false when the file cannot be written whole.
inline bool WriteTestFile(const std::filesystem::path& path, const Vector<uint8>& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

} // namespace GameEngine::TestFiles
