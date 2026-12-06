#pragma once

// In-memory .blend armatures and actions for tests: the structs of a bone, an armature, its object and pose, and an
// action of animation curves, with their type tables, written as BlendTestFiles.h writes a file. Each struct's layout
// matches the type table that names it.

#include "BlendTestFiles.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace GameEngine::TestFiles
{

// A data block of `elements`, copied byte for byte.
template <typename Element>
DataBlock MakeStructBlock(const char* code, std::uint32_t structIndex, std::uint64_t address,
                          const std::vector<Element>& elements)
{
    DataBlock block;
    block.Code = code;
    block.StructIndex = structIndex;
    block.Count = static_cast<std::uint32_t>(elements.size());
    block.Address = address;
    block.Bytes.resize(elements.size() * sizeof(Element));
    if (!elements.empty())
        std::memcpy(block.Bytes.data(), elements.data(), block.Bytes.size());
    return block;
}

inline constexpr char kObjectBlockCode[] = "OB\0";
inline constexpr char kArmatureBlockCode[] = "AR\0";
inline constexpr char kActionBlockCode[] = "AC\0";
inline constexpr short kObjectTypeArmature = 25;

struct SyntheticBlendId
{
    char Name[66] = {};
    std::int16_t Flag = 0;
};
static_assert(sizeof(SyntheticBlendId) == 68);

inline void CopyFixedIdName(char (&destination)[66], const std::string& name)
{
    std::memset(destination, 0, sizeof(destination));
    const std::size_t copyLength = std::min(name.size(), sizeof(destination) - 1);
    std::memcpy(destination, name.data(), copyLength);
}

struct SyntheticBlendListBase
{
    std::uint64_t First = 0;
    std::uint64_t Last = 0;
};
static_assert(sizeof(SyntheticBlendListBase) == 16);

// A bone: siblings by Next and Prev, children in ChildBase, and arm_mat as the file stores it, row-major with the
// translation in row 3, in the armature's frame (+X right, +Y forward, +Z up).
struct SyntheticBlendBone
{
    std::uint64_t Next = 0;
    std::uint64_t Prev = 0;
    SyntheticBlendListBase ChildBase;
    char Name[64] = {};
    Mathematics::Vector4 ArmMatRows[4];
};
static_assert(sizeof(SyntheticBlendBone) == 160);

struct SyntheticBlendArmature
{
    SyntheticBlendId Id;
    std::int32_t Pad0 = 0;
    SyntheticBlendListBase BoneBase;
};
static_assert(sizeof(SyntheticBlendArmature) == 88);

// One key of an animation curve: Knot holds (frame, value).
struct SyntheticBlendBezTriple
{
    Mathematics::Vector3 LeftHandle;
    Mathematics::Vector3 Knot;
    Mathematics::Vector3 RightHandle;
};
static_assert(sizeof(SyntheticBlendBezTriple) == 36);

struct SyntheticBlendFCurve
{
    std::uint64_t Next = 0;
    std::uint64_t Prev = 0;
    std::uint64_t BeztAddress = 0;
    std::uint64_t RnaPathAddress = 0;
    std::int32_t TotVert = 0;
    std::int32_t ArrayIndex = 0;
};
static_assert(sizeof(SyntheticBlendFCurve) == 40);

struct SyntheticBlendAction
{
    SyntheticBlendId Id;
    std::int32_t Pad0 = 0;
    SyntheticBlendListBase Curves;
    float FrameStart = 0.0f;
    float FrameEnd = 0.0f;
};
static_assert(sizeof(SyntheticBlendAction) == 96);

struct SyntheticBlendPoseChannel
{
    std::uint64_t Next = 0;
    std::uint64_t Prev = 0;
    char Name[64] = {};
    std::int16_t RotMode = 1;
    std::int16_t Pad[3] = {};
};
static_assert(sizeof(SyntheticBlendPoseChannel) == 88);

struct SyntheticBlendPose
{
    SyntheticBlendListBase ChanBase;
};
static_assert(sizeof(SyntheticBlendPose) == 16);

struct SyntheticBlendArmatureObject
{
    SyntheticBlendId Id;
    std::int16_t Type = kObjectTypeArmature;
    std::int16_t Pad0 = 0;
    std::uint64_t PoseAddress = 0;
    std::uint64_t DataAddress = 0;
};
static_assert(sizeof(SyntheticBlendArmatureObject) == 88);

inline void CopyFixedBoneName(char (&destination)[64], const std::string& name)
{
    std::memset(destination, 0, sizeof(destination));
    const std::size_t copyLength = std::min(name.size(), sizeof(destination) - 1);
    std::memcpy(destination, name.data(), copyLength);
}

// The struct indices of ArmatureActionSdna(), in its order.
inline constexpr std::uint32_t kRigLinkStructIndex = 0;
inline constexpr std::uint32_t kRigBoneStructIndex = 3;
inline constexpr std::uint32_t kRigArmatureStructIndex = 4;
inline constexpr std::uint32_t kRigBezTripleStructIndex = 5;
inline constexpr std::uint32_t kRigFCurveStructIndex = 6;
inline constexpr std::uint32_t kRigActionStructIndex = 7;
inline constexpr std::uint32_t kRigPoseChannelStructIndex = 8;
inline constexpr std::uint32_t kRigPoseStructIndex = 9;
inline constexpr std::uint32_t kRigObjectStructIndex = 10;

// Type tables for the structs above.
inline std::vector<unsigned char> ArmatureActionSdna()
{
    constexpr std::uint16_t kLinkBytes = 2 * sizeof(std::uint64_t);
    return Sdna({{"void", 0}, {"char", 1}, {"short", 2}, {"int", 4}, {"float", 4}},
                {
                    {"Link", kLinkBytes, {{"Link", "*next"}, {"Link", "*prev"}}},
                    {"ListBase", sizeof(SyntheticBlendListBase), {{"void", "*first"}, {"void", "*last"}}},
                    {"ID", sizeof(SyntheticBlendId), {{"char", "name[66]"}, {"short", "flag"}}},
                    {"Bone",
                     sizeof(SyntheticBlendBone),
                     {{"Bone", "*next"},
                      {"Bone", "*prev"},
                      {"ListBase", "childbase"},
                      {"char", "name[64]"},
                      {"float", "arm_mat[4][4]"}}},
                    {"bArmature",
                     sizeof(SyntheticBlendArmature),
                     {{"ID", "id"}, {"int", "_pad0"}, {"ListBase", "bonebase"}}},
                    {"BezTriple", sizeof(SyntheticBlendBezTriple), {{"float", "vec[3][3]"}}},
                    {"FCurve",
                     sizeof(SyntheticBlendFCurve),
                     {{"FCurve", "*next"},
                      {"FCurve", "*prev"},
                      {"BezTriple", "*bezt"},
                      {"char", "*rna_path"},
                      {"int", "totvert"},
                      {"int", "array_index"}}},
                    {"bAction",
                     sizeof(SyntheticBlendAction),
                     {{"ID", "id"},
                      {"int", "_pad0"},
                      {"ListBase", "curves"},
                      {"float", "frame_start"},
                      {"float", "frame_end"}}},
                    {"bPoseChannel",
                     sizeof(SyntheticBlendPoseChannel),
                     {{"bPoseChannel", "*next"},
                      {"bPoseChannel", "*prev"},
                      {"char", "name[64]"},
                      {"short", "rotmode"},
                      {"short", "_pad[3]"}}},
                    {"bPose", sizeof(SyntheticBlendPose), {{"ListBase", "chanbase"}}},
                    {"Object",
                     sizeof(SyntheticBlendArmatureObject),
                     {{"ID", "id"},
                      {"short", "type"},
                      {"short", "_pad0"},
                      {"bPose", "*pose"},
                      {"void", "*data"}}},
                });
}

} // namespace GameEngine::TestFiles
