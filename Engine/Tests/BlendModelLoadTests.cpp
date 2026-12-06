// ModelAsset .blend importer tests.
//
// Validates that ModelAsset::LoadFromBlendData / LoadFromData dispatch
// produce populated ModelAsset records on the 3 sample bundles' representative
// files. Mesh + skeleton extraction only (animation clips are Phase B3).
//
// Skip-gated when blend-samples/ is not extracted on this machine (the bundles
// are large + user-local + gitignored). Mirrors the BlendSmokeParseTests
// skip-gate convention from Phase B1.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include "BlendArmatureTestFiles.h"
#include "BlendTestFiles.h"
#include "EngineLogCapture.h"
#include "HumanoidRetargetTestUtils.h"
#include "StagedTestPaths.h"

namespace fs = std::filesystem;
using namespace GameEngine;

namespace
{

using TestFiles::CopyFixedBoneName;
using TestFiles::CopyFixedIdName;
using TestFiles::kActionBlockCode;
using TestFiles::kArmatureBlockCode;
using TestFiles::kObjectBlockCode;
using TestFiles::kObjectTypeArmature;
using TestFiles::kRigActionStructIndex;
using TestFiles::kRigArmatureStructIndex;
using TestFiles::kRigBezTripleStructIndex;
using TestFiles::kRigBoneStructIndex;
using TestFiles::kRigFCurveStructIndex;
using TestFiles::kRigLinkStructIndex;
using TestFiles::kRigObjectStructIndex;
using TestFiles::kRigPoseChannelStructIndex;
using TestFiles::kRigPoseStructIndex;
using TestFiles::MakeStructBlock;
using TestFiles::SyntheticBlendAction;
using TestFiles::SyntheticBlendArmature;
using TestFiles::SyntheticBlendArmatureObject;
using TestFiles::SyntheticBlendBezTriple;
using TestFiles::SyntheticBlendBone;
using TestFiles::SyntheticBlendFCurve;
using TestFiles::SyntheticBlendId;
using TestFiles::SyntheticBlendPose;
using TestFiles::SyntheticBlendPoseChannel;
using TestUtils::SidecarFor;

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

// Direct model load that exercises LoadFromData -> LoadFromBlendData without
// requiring a fully-wired AssetManager. Useful for the unit-style assertions
// in this file. PostLoad / auto-import tests use the AssetManager fixture.
struct DirectLoadResult
{
    bool ok = false;
    double parseMs = 0.0;
    std::shared_ptr<ModelAsset> asset;
};

DirectLoadResult LoadModelDirect(const fs::path& path)
{
    DirectLoadResult r;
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

// Loads `bytes` as a model named `fileName`, expects the load to fail, and returns the
// first error line that says the file is not a readable .blend file.
std::string LoadFailureError(const Vector<uint8>& bytes, const char* fileName)
{
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path(fileName));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        Logger::Log::Error("capture live");
        EXPECT_FALSE(asset->LoadFromData(bytes));
        Logger::Log::Flush();
    }
    EXPECT_NE(std::find(lines.begin(), lines.end(), "capture live"), lines.end()) << "the log capture saw nothing";
    return TestLog::FirstLineContaining(lines, "not a readable .blend file");
}

// A .blend with the 12-byte header of `version` ("405", "502") and one data block of a
// struct named `structName` whose length is zero.
Vector<uint8> BlendWithZeroLengthStruct(const char* version, const char* structName)
{
    constexpr std::size_t kVersionOffset = 9;
    constexpr std::size_t kBlockBytes = 16;
    TestFiles::DataBlock block;
    block.Bytes.resize(kBlockBytes);
    std::vector<unsigned char> blend =
        TestFiles::BlendWithTables(TestFiles::Sdna({}, {{structName, 0, {}}}), {block});
    std::memcpy(&blend[kVersionOffset], version, 3);
    return Vector<uint8>(blend.begin(), blend.end());
}

constexpr char kMeshBlockCode[] = "ME\0";
constexpr char kMaterialBlockCode[] = "MA\0";
constexpr short kObjectTypeMesh = 1;
constexpr uint32_t kLinkStructIndex = 0;
constexpr uint32_t kIdStructIndex = 1;
constexpr uint32_t kMaterialStructIndex = 2;
constexpr uint32_t kMVertStructIndex = 3;
constexpr uint32_t kMLoopStructIndex = 4;
constexpr uint32_t kMPolyStructIndex = 5;
constexpr uint32_t kMeshStructIndex = 6;
constexpr uint32_t kObjectStructIndex = 7;
constexpr uint64_t kMeshAddress = 0x1000;
constexpr char kBlendMethodSolid = 0;
constexpr char kBlendMethodClip = 3;
constexpr char kBlendMethodHashed = 4;
constexpr char kBlendMethodBlend = 5;
constexpr char kSurfaceRenderMethodDeferred = 0;
constexpr char kSurfaceRenderMethodForward = 1;

struct SyntheticBlendMaterialSpec
{
    std::string IdName;
    float Red = 0.8f;
    float Green = 0.8f;
    float Blue = 0.8f;
    float Alpha = 1.0f;
    float LegacyAlpha = 1.0f;
    float Roughness = 0.5f;
    float Metallic = 0.0f;
    float AlphaThreshold = 0.5f;
    char BlendMethod = kBlendMethodSolid;
    char SurfaceRenderMethod = kSurfaceRenderMethodDeferred;
};

struct SyntheticBlendMaterial
{
    SyntheticBlendId Id;
    float Red = 0.8f;
    float Green = 0.8f;
    float Blue = 0.8f;
    float Alpha = 1.0f;
    float LegacyAlpha = 1.0f;
    float Roughness = 0.5f;
    float Metallic = 0.0f;
    float AlphaThreshold = 0.5f;
    char BlendMethod = 0;
    char SurfaceRenderMethod = 0;
    char Pad[2] = {};
};
static_assert(sizeof(SyntheticBlendMaterial) == 104);

struct SyntheticBlendVert
{
    Mathematics::Vector3 Co;
};
static_assert(sizeof(SyntheticBlendVert) == 12);

struct SyntheticBlendLoop
{
    int32_t Vertex = 0;
};
static_assert(sizeof(SyntheticBlendLoop) == 4);

struct SyntheticBlendPoly
{
    int32_t LoopStart = 0;
    int32_t LoopCount = 0;
    int16_t MaterialSlot = 0;
    int16_t Pad = 0;
};
static_assert(sizeof(SyntheticBlendPoly) == 12);

struct SyntheticBlendMesh
{
    SyntheticBlendId Id;
    int32_t Pad0 = 0;
    uint64_t MatArrayAddress = 0;
    uint64_t VertsAddress = 0;
    uint64_t LoopsAddress = 0;
    uint64_t PolysAddress = 0;
    int32_t TotVert = 0;
    int32_t TotLoop = 0;
    int32_t TotPoly = 0;
    int16_t TotCol = 0;
    int16_t Pad1 = 0;
};
static_assert(sizeof(SyntheticBlendMesh) == 120);

struct SyntheticBlendObject
{
    SyntheticBlendId Id;
    int16_t Type = kObjectTypeMesh;
    int16_t Pad0 = 0;
    uint64_t DataAddress = 0;
    uint64_t MatArrayAddress = 0;
    uint64_t MatbitsAddress = 0;
    int32_t TotCol = 0;
    int32_t Pad1 = 0;
};
static_assert(sizeof(SyntheticBlendObject) == 104);

std::vector<unsigned char> BuildSyntheticMeshSdna()
{
    using TestFiles::Sdna;
    constexpr uint16_t kLinkBytes = 2 * sizeof(uint64_t);
    return Sdna(
        {{"void", 0}, {"char", 1}, {"short", 2}, {"int", 4}, {"float", 4}},
        {
            {"Link", kLinkBytes, {{"Link", "*next"}, {"Link", "*prev"}}},
            {"ID", sizeof(SyntheticBlendId), {{"char", "name[66]"}, {"short", "flag"}}},
            {"Material",
             sizeof(SyntheticBlendMaterial),
             {{"ID", "id"},
              {"float", "r"},
              {"float", "g"},
              {"float", "b"},
              {"float", "a"},
              {"float", "alpha"},
              {"float", "roughness"},
              {"float", "metallic"},
              {"float", "alpha_threshold"},
              {"char", "blend_method"},
              {"char", "surface_render_method"},
              {"char", "_pad[2]"}}},
            {"MVert", sizeof(SyntheticBlendVert), {{"float", "co[3]"}}},
            {"MLoop", sizeof(SyntheticBlendLoop), {{"int", "v"}}},
            {"MPoly",
             sizeof(SyntheticBlendPoly),
             {{"int", "loopstart"}, {"int", "totloop"}, {"short", "mat_nr"}, {"short", "_pad"}}},
            {"Mesh",
             sizeof(SyntheticBlendMesh),
             {{"ID", "id"},
              {"int", "_pad0"},
              {"Material", "**mat"},
              {"MVert", "*mvert"},
              {"MLoop", "*mloop"},
              {"MPoly", "*mpoly"},
              {"int", "totvert"},
              {"int", "totloop"},
              {"int", "totpoly"},
              {"short", "totcol"},
              {"short", "_pad1"}}},
            {"Object",
             sizeof(SyntheticBlendObject),
             {{"ID", "id"},
              {"short", "type"},
              {"short", "_pad0"},
              {"void", "*data"},
              {"Material", "**mat"},
              {"char", "*matbits"},
              {"int", "totcol"},
              {"int", "_pad1"}}},
        });
}

TestFiles::DataBlock MakeRawDataBlock(uint64_t address, const void* data, size_t byteCount)
{
    TestFiles::DataBlock block;
    block.Code = "DATA";
    block.StructIndex = kLinkStructIndex;
    block.Address = address;
    block.Bytes.resize(byteCount);
    if (byteCount > 0)
        std::memcpy(block.Bytes.data(), data, byteCount);
    // Link is 16 bytes; keep nr * 16 <= m_len for blocks shorter than 16 bytes too.
    block.Count = static_cast<uint32_t>(block.Bytes.size() / (2 * sizeof(uint64_t)));
    return block;
}

struct SyntheticBlendBuildOptions
{
    int TrianglesPerSlot = 1;
    const char* Version = "405";
    int MeshTotColOverride = -1;
    std::vector<std::pair<size_t, uint64_t>> MeshSlotAddressOverrides;
    std::vector<TestFiles::DataBlock> ExtraBlocks;
    bool IncludeObject = false;
    int ObjectTotCol = 0;
    std::vector<int> ObjectSlotMaterialIndices;
    std::vector<uint8_t> ObjectMatbits;
};

std::vector<uint64_t> ResolveSyntheticMaterialPointers(const std::vector<uint64_t>& materialAddresses,
                                                       const std::vector<int>& slotMaterialIndices)
{
    std::vector<uint64_t> pointers;
    pointers.reserve(slotMaterialIndices.size());
    for (const int materialIndex : slotMaterialIndices)
    {
        const uint64_t address =
            (materialIndex >= 0 && static_cast<size_t>(materialIndex) < materialAddresses.size())
                ? materialAddresses[static_cast<size_t>(materialIndex)]
                : 0u;
        pointers.push_back(address);
    }
    return pointers;
}

// Builds a synthetic 64-bit .blend holding one mesh, optional materials, optional owning
// object, and per-slot triangle geometry. Each entry in `slotMaterialIndices` maps a mesh
// slot to an index into `materials`, or -1 for an empty slot pointer.
Vector<uint8> BuildSyntheticMaterialBlend(const std::vector<SyntheticBlendMaterialSpec>& materials,
                                          const std::vector<int>& slotMaterialIndices,
                                          const SyntheticBlendBuildOptions& options)
{
    constexpr uint64_t kVertsAddress = 0x2000;
    constexpr uint64_t kLoopsAddress = 0x3000;
    constexpr uint64_t kPolysAddress = 0x4000;
    constexpr uint64_t kMatArrayAddress = 0x5000;
    constexpr uint64_t kObjectAddress = 0x5400;
    constexpr uint64_t kObjectMatArrayAddress = 0x5600;
    constexpr uint64_t kObjectMatbitsAddress = 0x5800;
    constexpr uint64_t kMaterialBaseAddress = 0x6000;
    constexpr uint64_t kMaterialAddressStride = 0x100;

    std::vector<TestFiles::DataBlock> blocks;
    std::vector<uint64_t> materialAddresses;
    materialAddresses.reserve(materials.size());
    for (size_t index = 0; index < materials.size(); ++index)
    {
        const SyntheticBlendMaterialSpec& spec = materials[index];
        SyntheticBlendMaterial record{};
        CopyFixedIdName(record.Id.Name, spec.IdName);
        record.Red = spec.Red;
        record.Green = spec.Green;
        record.Blue = spec.Blue;
        record.Alpha = spec.Alpha;
        record.LegacyAlpha = spec.LegacyAlpha;
        record.Roughness = spec.Roughness;
        record.Metallic = spec.Metallic;
        record.AlphaThreshold = spec.AlphaThreshold;
        record.BlendMethod = spec.BlendMethod;
        record.SurfaceRenderMethod = spec.SurfaceRenderMethod;

        const uint64_t address = kMaterialBaseAddress + static_cast<uint64_t>(index) * kMaterialAddressStride;
        materialAddresses.push_back(address);
        blocks.push_back(MakeStructBlock(kMaterialBlockCode, kMaterialStructIndex, address,
                                         std::vector<SyntheticBlendMaterial>{record}));
    }

    for (const TestFiles::DataBlock& extraBlock : options.ExtraBlocks)
        blocks.push_back(extraBlock);

    uint64_t matArrayAddress = 0;
    if (!slotMaterialIndices.empty())
    {
        std::vector<uint64_t> slotPointers = ResolveSyntheticMaterialPointers(materialAddresses, slotMaterialIndices);
        for (const auto& [slotIndex, address] : options.MeshSlotAddressOverrides)
        {
            if (slotIndex < slotPointers.size())
                slotPointers[slotIndex] = address;
        }
        blocks.push_back(MakeRawDataBlock(kMatArrayAddress, slotPointers.data(),
                                          slotPointers.size() * sizeof(uint64_t)));
        matArrayAddress = kMatArrayAddress;
    }

    const int declaredTotCol =
        options.MeshTotColOverride >= 0 ? options.MeshTotColOverride : static_cast<int>(slotMaterialIndices.size());
    const int slotCount = std::max<int>(1, declaredTotCol);
    std::vector<SyntheticBlendVert> verts;
    std::vector<SyntheticBlendLoop> loops;
    std::vector<SyntheticBlendPoly> polys;
    for (int slot = 0; slot < slotCount; ++slot)
    {
        if (options.TrianglesPerSlot == 1)
        {
            const int32_t baseVert = static_cast<int32_t>(verts.size());
            const float offsetX = static_cast<float>(slot * 4);
            verts.push_back({Mathematics::Vector3(offsetX, 0.0f, 0.0f)});
            verts.push_back({Mathematics::Vector3(offsetX + 1.0f, 0.0f, 0.0f)});
            verts.push_back({Mathematics::Vector3(offsetX, 1.0f, 0.0f)});

            const int32_t loopStart = static_cast<int32_t>(loops.size());
            loops.push_back({baseVert + 0});
            loops.push_back({baseVert + 1});
            loops.push_back({baseVert + 2});

            SyntheticBlendPoly poly{};
            poly.LoopStart = loopStart;
            poly.LoopCount = 3;
            poly.MaterialSlot = static_cast<int16_t>(slot);
            polys.push_back(poly);
        }
        else
        {
            // Shared-vertex strip with interleaved triangle order so vertex-cache optimization
            // reorders opaque submeshes while Blend submeshes keep their authored order.
            const int32_t baseVert = static_cast<int32_t>(verts.size());
            const int cols = options.TrianglesPerSlot + 1;
            const float offsetX = static_cast<float>(slot * 100);
            for (int col = 0; col < cols; ++col)
            {
                verts.push_back({Mathematics::Vector3(offsetX + static_cast<float>(col), 0.0f, 0.0f)});
                verts.push_back({Mathematics::Vector3(offsetX + static_cast<float>(col), 1.0f, 0.0f)});
            }
            for (int pass = 0; pass < 2; ++pass)
            {
                for (int col = options.TrianglesPerSlot - 1 - pass; col >= 0; col -= 2)
                {
                    const int32_t loopStart = static_cast<int32_t>(loops.size());
                    loops.push_back({baseVert + col * 2});
                    loops.push_back({baseVert + (col + 1) * 2});
                    loops.push_back({baseVert + col * 2 + 1});

                    SyntheticBlendPoly poly{};
                    poly.LoopStart = loopStart;
                    poly.LoopCount = 3;
                    poly.MaterialSlot = static_cast<int16_t>(slot);
                    polys.push_back(poly);
                }
            }
        }
    }

    blocks.push_back(MakeStructBlock("DATA", kMVertStructIndex, kVertsAddress, verts));
    blocks.push_back(MakeStructBlock("DATA", kMLoopStructIndex, kLoopsAddress, loops));
    blocks.push_back(MakeStructBlock("DATA", kMPolyStructIndex, kPolysAddress, polys));

    SyntheticBlendMesh mesh{};
    CopyFixedIdName(mesh.Id.Name, "MEPanel");
    mesh.MatArrayAddress = matArrayAddress;
    mesh.VertsAddress = kVertsAddress;
    mesh.LoopsAddress = kLoopsAddress;
    mesh.PolysAddress = kPolysAddress;
    mesh.TotVert = static_cast<int32_t>(verts.size());
    mesh.TotLoop = static_cast<int32_t>(loops.size());
    mesh.TotPoly = static_cast<int32_t>(polys.size());
    mesh.TotCol = static_cast<int16_t>(declaredTotCol);
    blocks.push_back(MakeStructBlock(kMeshBlockCode, kMeshStructIndex, kMeshAddress,
                                     std::vector<SyntheticBlendMesh>{mesh}));

    if (options.IncludeObject)
    {
        uint64_t objectMatAddress = 0;
        if (!options.ObjectSlotMaterialIndices.empty())
        {
            const std::vector<uint64_t> objectPointers =
                ResolveSyntheticMaterialPointers(materialAddresses, options.ObjectSlotMaterialIndices);
            blocks.push_back(MakeRawDataBlock(kObjectMatArrayAddress, objectPointers.data(),
                                              objectPointers.size() * sizeof(uint64_t)));
            objectMatAddress = kObjectMatArrayAddress;
        }

        uint64_t objectMatbitsAddress = 0;
        if (!options.ObjectMatbits.empty())
        {
            blocks.push_back(MakeRawDataBlock(kObjectMatbitsAddress, options.ObjectMatbits.data(),
                                              options.ObjectMatbits.size()));
            objectMatbitsAddress = kObjectMatbitsAddress;
        }

        SyntheticBlendObject object{};
        CopyFixedIdName(object.Id.Name, "OBPanel");
        object.Type = kObjectTypeMesh;
        object.DataAddress = kMeshAddress;
        object.MatArrayAddress = objectMatAddress;
        object.MatbitsAddress = objectMatbitsAddress;
        object.TotCol = options.ObjectTotCol;
        blocks.push_back(MakeStructBlock(kObjectBlockCode, kObjectStructIndex, kObjectAddress,
                                         std::vector<SyntheticBlendObject>{object}));
    }

    std::vector<unsigned char> blend = TestFiles::BlendWithTables(BuildSyntheticMeshSdna(), blocks);
    constexpr std::size_t kVersionOffset = 9;
    std::memcpy(&blend[kVersionOffset], options.Version, 3);
    return Vector<uint8>(blend.begin(), blend.end());
}

constexpr short kRotModeZxy = 5;

// Builds a synthetic 64-bit .blend with a two-bone Armature (Root -> Child),
// an Armature Object whose Pose sets Child's rotation mode to ZXY, and an
// Action driving Child's Euler rotation channels.
Vector<uint8> BuildSyntheticSkeletonAndActionBlend()
{
    constexpr uint16_t kLinkBytes = 2 * sizeof(uint64_t);
    const std::vector<unsigned char> sdna = TestFiles::ArmatureActionSdna();

    constexpr uint64_t kRootBoneAddress = 0x1000;
    constexpr uint64_t kChildBoneAddress = 0x1200;
    constexpr uint64_t kArmatureAddress = 0x1400;
    constexpr uint64_t kPoseChannelAddress = 0x1600;
    constexpr uint64_t kPoseAddress = 0x1800;
    constexpr uint64_t kRigObjectAddress = 0x1A00;
    constexpr uint64_t kRnaPathAddress = 0x1C00;
    constexpr uint64_t kBeztXAddress = 0x1E00;
    constexpr uint64_t kBeztYAddress = 0x1F00;
    constexpr uint64_t kBeztZAddress = 0x2000;
    constexpr uint64_t kFCurveXAddress = 0x2200;
    constexpr uint64_t kFCurveYAddress = 0x2300;
    constexpr uint64_t kFCurveZAddress = 0x2400;
    constexpr uint64_t kActionAddress = 0x2600;
    constexpr float kQuarterTurn = 1.5707963267948966f;
    constexpr float kSixthTurn = 1.0471975511965976f;
    constexpr float kEighthTurn = 0.7853981633974483f;

    // Root: +90 deg around Blender +Z, translated to (1, 2, 3).
    SyntheticBlendBone rootBone{};
    CopyFixedBoneName(rootBone.Name, "Root");
    rootBone.ChildBase = {kChildBoneAddress, kChildBoneAddress};
    rootBone.ArmMatRows[0] = Mathematics::Vector4(0.0f, -1.0f, 0.0f, 0.0f);
    rootBone.ArmMatRows[1] = Mathematics::Vector4(1.0f, 0.0f, 0.0f, 0.0f);
    rootBone.ArmMatRows[2] = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    rootBone.ArmMatRows[3] = Mathematics::Vector4(1.0f, 2.0f, 3.0f, 1.0f);

    // Child: Root rotation * (+90 deg around Blender +X) * scale 2, translated to (1, 6, 5).
    SyntheticBlendBone childBone{};
    CopyFixedBoneName(childBone.Name, "Child");
    childBone.ArmMatRows[0] = Mathematics::Vector4(0.0f, 0.0f, 2.0f, 0.0f);
    childBone.ArmMatRows[1] = Mathematics::Vector4(2.0f, 0.0f, 0.0f, 0.0f);
    childBone.ArmMatRows[2] = Mathematics::Vector4(0.0f, 2.0f, 0.0f, 0.0f);
    childBone.ArmMatRows[3] = Mathematics::Vector4(1.0f, 6.0f, 5.0f, 1.0f);

    SyntheticBlendArmature armature{};
    CopyFixedIdName(armature.Id.Name, "ARRig");
    armature.BoneBase = {kRootBoneAddress, kRootBoneAddress};

    SyntheticBlendPoseChannel poseChannel{};
    CopyFixedBoneName(poseChannel.Name, "Child");
    poseChannel.RotMode = kRotModeZxy;

    SyntheticBlendPose pose{};
    pose.ChanBase = {kPoseChannelAddress, kPoseChannelAddress};

    SyntheticBlendArmatureObject rigObject{};
    CopyFixedIdName(rigObject.Id.Name, "OBRig");
    rigObject.Type = kObjectTypeArmature;
    rigObject.PoseAddress = kPoseAddress;
    rigObject.DataAddress = kArmatureAddress;

    const std::string rnaPath = "pose.bones[\"Child\"].rotation_euler";
    std::vector<uint8_t> rnaPathBytes(rnaPath.begin(), rnaPath.end());
    rnaPathBytes.push_back(0);
    // Pad to 16 bytes so Link block count stays non-zero and null-terminated.
    while (rnaPathBytes.size() % kLinkBytes != 0)
        rnaPathBytes.push_back(0);

    SyntheticBlendBezTriple knotX{};
    knotX.Knot = Mathematics::Vector3(0.0f, kQuarterTurn, 0.0f);
    SyntheticBlendBezTriple knotY{};
    knotY.Knot = Mathematics::Vector3(0.0f, kSixthTurn, 0.0f);
    SyntheticBlendBezTriple knotZ{};
    knotZ.Knot = Mathematics::Vector3(0.0f, kEighthTurn, 0.0f);

    SyntheticBlendFCurve curveX{};
    curveX.Next = kFCurveYAddress;
    curveX.BeztAddress = kBeztXAddress;
    curveX.RnaPathAddress = kRnaPathAddress;
    curveX.TotVert = 1;
    curveX.ArrayIndex = 0;

    SyntheticBlendFCurve curveY{};
    curveY.Next = kFCurveZAddress;
    curveY.Prev = kFCurveXAddress;
    curveY.BeztAddress = kBeztYAddress;
    curveY.RnaPathAddress = kRnaPathAddress;
    curveY.TotVert = 1;
    curveY.ArrayIndex = 1;

    SyntheticBlendFCurve curveZ{};
    curveZ.Prev = kFCurveYAddress;
    curveZ.BeztAddress = kBeztZAddress;
    curveZ.RnaPathAddress = kRnaPathAddress;
    curveZ.TotVert = 1;
    curveZ.ArrayIndex = 2;

    SyntheticBlendAction action{};
    CopyFixedIdName(action.Id.Name, "ACTwist");
    action.Curves = {kFCurveXAddress, kFCurveZAddress};
    action.FrameStart = 0.0f;
    action.FrameEnd = 24.0f;

    TestFiles::DataBlock rnaPathBlock;
    rnaPathBlock.Code = "DATA";
    rnaPathBlock.StructIndex = kRigLinkStructIndex;
    rnaPathBlock.Address = kRnaPathAddress;
    rnaPathBlock.Bytes.assign(rnaPathBytes.begin(), rnaPathBytes.end());
    rnaPathBlock.Count = static_cast<uint32_t>(rnaPathBytes.size() / kLinkBytes);

    const std::vector<TestFiles::DataBlock> blocks = {
        MakeStructBlock("DATA", kRigBoneStructIndex, kRootBoneAddress, std::vector<SyntheticBlendBone>{rootBone}),
        MakeStructBlock("DATA", kRigBoneStructIndex, kChildBoneAddress, std::vector<SyntheticBlendBone>{childBone}),
        MakeStructBlock(kArmatureBlockCode, kRigArmatureStructIndex, kArmatureAddress,
                        std::vector<SyntheticBlendArmature>{armature}),
        MakeStructBlock("DATA", kRigPoseChannelStructIndex, kPoseChannelAddress,
                        std::vector<SyntheticBlendPoseChannel>{poseChannel}),
        MakeStructBlock("DATA", kRigPoseStructIndex, kPoseAddress, std::vector<SyntheticBlendPose>{pose}),
        MakeStructBlock(kObjectBlockCode, kRigObjectStructIndex, kRigObjectAddress,
                        std::vector<SyntheticBlendArmatureObject>{rigObject}),
        rnaPathBlock,
        MakeStructBlock("DATA", kRigBezTripleStructIndex, kBeztXAddress, std::vector<SyntheticBlendBezTriple>{knotX}),
        MakeStructBlock("DATA", kRigBezTripleStructIndex, kBeztYAddress, std::vector<SyntheticBlendBezTriple>{knotY}),
        MakeStructBlock("DATA", kRigBezTripleStructIndex, kBeztZAddress, std::vector<SyntheticBlendBezTriple>{knotZ}),
        MakeStructBlock("DATA", kRigFCurveStructIndex, kFCurveXAddress, std::vector<SyntheticBlendFCurve>{curveX}),
        MakeStructBlock("DATA", kRigFCurveStructIndex, kFCurveYAddress, std::vector<SyntheticBlendFCurve>{curveY}),
        MakeStructBlock("DATA", kRigFCurveStructIndex, kFCurveZAddress, std::vector<SyntheticBlendFCurve>{curveZ}),
        MakeStructBlock(kActionBlockCode, kRigActionStructIndex, kActionAddress,
                        std::vector<SyntheticBlendAction>{action}),
    };

    const std::vector<unsigned char> blend = TestFiles::BlendWithTables(sdna, blocks);
    return Vector<uint8>(blend.begin(), blend.end());
}

void ExpectMatrixNear(const Mathematics::Matrix4x4& actual,
                      const Mathematics::Matrix4x4& expected,
                      float tolerance)
{
    const float* actualValues = actual.Data();
    const float* expectedValues = expected.Data();
    for (int element = 0; element < 16; ++element)
    {
        EXPECT_NEAR(actualValues[element], expectedValues[element], tolerance) << "element " << element;
    }
}

void ExpectQuatEquivalent(const Mathematics::Quaternion& actual,
                          const Mathematics::Quaternion& expected,
                          float tolerance)
{
    const glm::quat& actualRaw = actual.GetGLM();
    const glm::quat& expectedRaw = expected.GetGLM();
    const float alignment = std::fabs(glm::dot(actualRaw, expectedRaw));
    EXPECT_NEAR(alignment, 1.0f, tolerance)
        << "actual=(" << actualRaw.x << ", " << actualRaw.y << ", " << actualRaw.z << ", " << actualRaw.w
        << ") expected=(" << expectedRaw.x << ", " << expectedRaw.y << ", " << expectedRaw.z << ", "
        << expectedRaw.w << ")";
}

class BlendModelLoadTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_SamplesRoot = SamplesRoot();
        std::error_code ec;
        m_HasSamples = fs::is_directory(m_SamplesRoot, ec) && !ec;
    }

    fs::path m_SamplesRoot;
    bool m_HasSamples = false;
};

// Largest sample: human_base_meshes_bundle.blend. The plan-blender §6 matrix
// notes 227 meshes, 0 armatures (a pure mesh-pack file).
TEST_F(BlendModelLoadTests, HumanBaseMeshesBundle_LoadsManyMeshesNoArmature)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "human-base" / "human-base-meshes-bundle-v1.4.1" / "human_base_meshes_bundle.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << file.string();

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok) << "LoadFromData failed for " << file.string();
    ASSERT_NE(result.asset, nullptr);

    // Bundle contains many meshes (227).
    // Use a generous lower bound so the test isn't brittle to fbtBlend's
    // datablock filtering.
    EXPECT_GT(result.asset->GetMeshCount(), 50u) << "Expected many meshes from human-base bundle";

    // The bundle has no armatures (skeleton id stays 0).
    EXPECT_EQ(result.asset->GetSkeletonId(), 0u)
        << "human-base bundle is mesh-only; no armature expected";

    std::printf("[BlendModelLoadTests] human_base_meshes_bundle.blend: meshes=%u, parseMs=%.2f\n",
                result.asset->GetMeshCount(), result.parseMs);
    std::fflush(stdout);
}

// Ellie animation file: 1 armature, dozens of bones, many actions.
TEST_F(BlendModelLoadTests, EllieAnimation_LoadsArmatureWithBones)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << file.string();

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok) << "LoadFromData failed for " << file.string();
    ASSERT_NE(result.asset, nullptr);

    // Armature should produce a skeleton. ellie_animation has a humanoid
    // armature so we expect SkeletonId > 0 and a non-trivial bone count.
    ASSERT_NE(result.asset->GetSkeletonId(), 0u)
        << "ellie_animation must produce a skeleton";

    auto& store = ::GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const auto* skel = store.Get(result.asset->GetSkeletonId());
    ASSERT_NE(skel, nullptr);
    EXPECT_GT(skel->BoneCount, 20u)
        << "Humanoid rig should have at least ~24 anatomical bones";
    EXPECT_EQ(skel->BoneNames.size(), skel->BoneCount);
    EXPECT_EQ(skel->Parent.size(), skel->BoneCount);

    // Animation metadata: actions present (B3 will load the curves; B2 just
    // populates the names list).
    EXPECT_TRUE(result.asset->HasAnimations())
        << "Ellie animation file must report HasAnimations=true";
    EXPECT_GT(result.asset->GetAnimationNames().size(), 0u);

    std::printf("[BlendModelLoadTests] ellie_animation.blend: bones=%u, actions=%zu, parseMs=%.2f\n",
                skel->BoneCount,
                result.asset->GetAnimationNames().size(),
                result.parseMs);
    std::fflush(stdout);
}

// Smallest sample: pendulum.blend — minimal-case load to make sure the
// importer doesn't choke on a tiny file.
TEST_F(BlendModelLoadTests, Pendulum_MinimalCaseLoadsCleanly)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "anim-fund-rigs" / "animation_fundamental_rigs_release_01" / "pendulum.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << file.string();

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok) << "LoadFromData failed for " << file.string();
    ASSERT_NE(result.asset, nullptr);

    // Pendulum is a tiny rig sample; either meshes, an armature, or both.
    const bool hasGeometry  = result.asset->GetMeshCount() > 0;
    const bool hasSkeleton  = result.asset->GetSkeletonId() != 0;
    const bool hasAnimation = result.asset->HasAnimations();
    EXPECT_TRUE(hasGeometry || hasSkeleton || hasAnimation)
        << "Pendulum must produce SOMETHING — empty load means importer is broken";

    std::printf("[BlendModelLoadTests] pendulum.blend: meshes=%u, hasSkeleton=%d, hasAnim=%d, parseMs=%.2f\n",
                result.asset->GetMeshCount(), hasSkeleton ? 1 : 0,
                hasAnimation ? 1 : 0, result.parseMs);
    std::fflush(stdout);
}

// Junk under a .blend name goes through the zstd then gzip decoders; both
// reject it and the load fails cleanly with the asset marked Failed.
TEST_F(BlendModelLoadTests, JunkBytesUnderBlendNameFailToLoad)
{
    const std::string junk = "not a blend\n";
    const Vector<uint8> bytes(junk.begin(), junk.end());
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("junk.blend"));
    EXPECT_FALSE(asset->LoadFromData(bytes));
    EXPECT_EQ(asset->GetState(), AssetState::Failed);
}

// By default, Blender 5.0 and later start a file with a 17-byte header the parser does not
// read. The error names that case and points at FBX or glTF instead of asking
// for a save from Blender, which would write the same header again.
TEST_F(BlendModelLoadTests, Blender5HeaderReportsUnsupportedVersion)
{
    // The header, then zeros where the first block would start.
    constexpr std::size_t kZeroBlockBytes = 64;
    const std::string header = "BLENDER17-01v0502";
    Vector<uint8> bytes(header.begin(), header.end());
    bytes.resize(bytes.size() + kZeroBlockBytes, 0);
    const std::string error = LoadFailureError(bytes, "blender5.blend");
    EXPECT_NE(error.find("saved by Blender 5.0 or later"), std::string::npos) << error;
    EXPECT_EQ(error.find("save it again"), std::string::npos) << error;
}

// A .blend whose data blocks are corrupt (a block of a struct of length zero
// that states one element) is refused, and the error names the problem and
// the fix.
TEST_F(BlendModelLoadTests, CorruptBlendReportsTheProblemAndTheFix)
{
    const std::string error = LoadFailureError(BlendWithZeroLengthStruct("405", "rctf"), "corrupt.blend");
    EXPECT_NE(error.find("truncated or corrupt"), std::string::npos) << error;
    EXPECT_NE(error.find("save it again from Blender"), std::string::npos) << error;
}

// Blender 5.0 and later can also write the 12-byte header ("BLENDER-v502") with
// the legacy file format option. The parser refuses the data blocks of such a
// file, and the error names Blender 5 instead of a corrupt file.
TEST_F(BlendModelLoadTests, Blender5LegacyHeaderReportsUnsupportedVersion)
{
    const std::string error = LoadFailureError(BlendWithZeroLengthStruct("502", "raw_data"), "blender5-legacy.blend");
    EXPECT_NE(error.find("saved by Blender 5.0 or later"), std::string::npos) << error;
    EXPECT_EQ(error.find("truncated or corrupt"), std::string::npos) << error;
}

TEST_F(BlendModelLoadTests, BlendMaterials_ImportsOpaqueBlendAndMaskSlots)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAWall",
         .Red = 0.2f,
         .Green = 0.4f,
         .Blue = 0.6f,
         .Alpha = 1.0f,
         .Roughness = 0.7f,
         .Metallic = 0.1f,
         .AlphaThreshold = 0.5f,
         .BlendMethod = kBlendMethodSolid,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
        {.IdName = "MAGlass",
         .Red = 0.9f,
         .Green = 0.95f,
         .Blue = 1.0f,
         .Alpha = 0.35f,
         .Roughness = 0.1f,
         .Metallic = 0.0f,
         .AlphaThreshold = 0.5f,
         .BlendMethod = kBlendMethodBlend,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
        {.IdName = "MAFoliage",
         .Red = 0.3f,
         .Green = 0.7f,
         .Blue = 0.2f,
         .Alpha = 1.0f,
         .Roughness = 0.6f,
         .Metallic = 0.0f,
         .AlphaThreshold = 0.35f,
         .BlendMethod = kBlendMethodClip,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {0, 1, 2}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("materials.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 3u);
    ASSERT_EQ(materials.size(), 3u);

    EXPECT_EQ(meshes[0].MaterialIndex, 0u);
    EXPECT_EQ(meshes[1].MaterialIndex, 1u);
    EXPECT_EQ(meshes[2].MaterialIndex, 2u);

    const ImportedMaterialData& wall = materials[meshes[0].MaterialIndex];
    EXPECT_EQ(wall.Name, "Wall");
    EXPECT_EQ(wall.AlphaMode, AlphaMode::Opaque);
    EXPECT_FLOAT_EQ(wall.DiffuseColor[0], 0.2f);
    EXPECT_FLOAT_EQ(wall.DiffuseColor[1], 0.4f);
    EXPECT_FLOAT_EQ(wall.DiffuseColor[2], 0.6f);
    EXPECT_FLOAT_EQ(wall.DiffuseColor[3], 1.0f);
    EXPECT_FLOAT_EQ(wall.Metallic, 0.1f);
    EXPECT_FLOAT_EQ(wall.Roughness, 0.7f);

    const ImportedMaterialData& glass = materials[meshes[1].MaterialIndex];
    EXPECT_EQ(glass.Name, "Glass");
    EXPECT_EQ(glass.AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(glass.DiffuseColor[0], 0.9f);
    EXPECT_FLOAT_EQ(glass.DiffuseColor[1], 0.95f);
    EXPECT_FLOAT_EQ(glass.DiffuseColor[2], 1.0f);
    EXPECT_FLOAT_EQ(glass.DiffuseColor[3], 0.35f);
    EXPECT_FLOAT_EQ(glass.Roughness, 0.1f);

    const ImportedMaterialData& foliage = materials[meshes[2].MaterialIndex];
    EXPECT_EQ(foliage.Name, "Foliage");
    EXPECT_EQ(foliage.AlphaMode, AlphaMode::Mask);
    EXPECT_FLOAT_EQ(foliage.AlphaCutoff, 0.35f);
    EXPECT_FLOAT_EQ(foliage.DiffuseColor[0], 0.3f);
    EXPECT_FLOAT_EQ(foliage.DiffuseColor[1], 0.7f);
    EXPECT_FLOAT_EQ(foliage.DiffuseColor[2], 0.2f);
    EXPECT_FLOAT_EQ(foliage.DiffuseColor[3], 1.0f);
}

TEST_F(BlendModelLoadTests, BlendMaterials_Blender42SurfaceRenderMethodForwardMarksBlend)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MADithered",
         .Alpha = 1.0f,
         .BlendMethod = kBlendMethodSolid,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
        {.IdName = "MABlended42",
         .Alpha = 0.5f,
         .BlendMethod = kBlendMethodSolid,
         .SurfaceRenderMethod = kSurfaceRenderMethodForward},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "402";
    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {0, 1}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("blender42_materials.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 2u);
    ASSERT_EQ(materials.size(), 2u);
    EXPECT_EQ(materials[meshes[0].MaterialIndex].Name, "Dithered");
    EXPECT_EQ(materials[meshes[0].MaterialIndex].AlphaMode, AlphaMode::Opaque);
    EXPECT_EQ(materials[meshes[1].MaterialIndex].Name, "Blended42");
    EXPECT_EQ(materials[meshes[1].MaterialIndex].AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(materials[meshes[1].MaterialIndex].DiffuseColor[3], 0.5f);
}

TEST_F(BlendModelLoadTests, BlendMaterials_AlphaHashedIsOpaqueAndDuplicateSlotsDeduplicate)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAHashed",
         .Red = 0.5f,
         .Green = 0.5f,
         .Blue = 0.5f,
         .Alpha = 0.75f,
         .BlendMethod = kBlendMethodHashed,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {0, 0}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("hashed_dup.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 2u);
    ASSERT_EQ(materials.size(), 1u);
    EXPECT_EQ(meshes[0].MaterialIndex, 0u);
    EXPECT_EQ(meshes[1].MaterialIndex, 0u);
    EXPECT_EQ(materials[0].Name, "Hashed");
    EXPECT_EQ(materials[0].AlphaMode, AlphaMode::Opaque);
}

TEST_F(BlendModelLoadTests, BlendMaterials_NoMaterialsAndEmptySlotUseDefaultOpaque)
{
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    const Vector<uint8> noMatBytes = BuildSyntheticMaterialBlend({}, {}, options);
    const auto noMatAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("no_materials.blend"));
    ASSERT_TRUE(noMatAsset->LoadFromData(noMatBytes));
    ASSERT_EQ(noMatAsset->GetMeshCount(), 1u);
    ASSERT_EQ(noMatAsset->GetMaterials().size(), 1u);
    EXPECT_EQ(noMatAsset->GetMeshes()[0].MaterialIndex, 0u);
    EXPECT_EQ(noMatAsset->GetMaterials()[0].Name, "DefaultMaterial");
    EXPECT_EQ(noMatAsset->GetMaterials()[0].AlphaMode, AlphaMode::Opaque);
    EXPECT_FLOAT_EQ(noMatAsset->GetMaterials()[0].DiffuseColor[0], 0.8f);
    EXPECT_FLOAT_EQ(noMatAsset->GetMaterials()[0].DiffuseColor[3], 1.0f);

    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAGlass",
         .Alpha = 0.4f,
         .BlendMethod = kBlendMethodBlend,
         .SurfaceRenderMethod = kSurfaceRenderMethodDeferred},
    };
    const Vector<uint8> emptySlotBytes = BuildSyntheticMaterialBlend(specs, {-1, 0}, options);
    const auto emptySlotAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("empty_slot.blend"));
    ASSERT_TRUE(emptySlotAsset->LoadFromData(emptySlotBytes));
    ASSERT_EQ(emptySlotAsset->GetMeshCount(), 2u);
    ASSERT_EQ(emptySlotAsset->GetMaterials().size(), 2u);
    EXPECT_EQ(emptySlotAsset->GetMaterials()[emptySlotAsset->GetMeshes()[0].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(emptySlotAsset->GetMaterials()[emptySlotAsset->GetMeshes()[0].MaterialIndex].AlphaMode,
              AlphaMode::Opaque);
    EXPECT_EQ(emptySlotAsset->GetMaterials()[emptySlotAsset->GetMeshes()[1].MaterialIndex].Name, "Glass");
    EXPECT_EQ(emptySlotAsset->GetMaterials()[emptySlotAsset->GetMeshes()[1].MaterialIndex].AlphaMode,
              AlphaMode::Blend);
}

TEST_F(BlendModelLoadTests, BlendMaterials_PostLoadPreservesAuthoredTriangleOrderForBlendSubmesh)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MASolid", .BlendMethod = kBlendMethodSolid},
        {.IdName = "MAHairCards", .Alpha = 0.5f, .BlendMethod = kBlendMethodBlend},
    };
    SyntheticBlendBuildOptions options;
    options.TrianglesPerSlot = 16;
    options.Version = "400";
    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {0, 1}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("hair_cards.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));
    ASSERT_EQ(asset->GetMeshCount(), 2u);
    const Vector<uint32> authoredOpaqueIndices = asset->GetMeshes()[0].Indices;
    const Vector<uint32> authoredBlendIndices = asset->GetMeshes()[1].Indices;

    asset->PostLoad();

    ASSERT_EQ(asset->GetMeshCount(), 2u);
    ASSERT_LT(asset->GetMeshes()[0].MaterialIndex, asset->GetMaterials().size());
    ASSERT_LT(asset->GetMeshes()[1].MaterialIndex, asset->GetMaterials().size());
    EXPECT_EQ(asset->GetMaterials()[asset->GetMeshes()[0].MaterialIndex].AlphaMode, AlphaMode::Opaque);
    EXPECT_EQ(asset->GetMaterials()[asset->GetMeshes()[1].MaterialIndex].AlphaMode, AlphaMode::Blend);
    EXPECT_NE(asset->GetMeshes()[0].Indices, authoredOpaqueIndices);
    EXPECT_EQ(asset->GetMeshes()[1].Indices, authoredBlendIndices);
}

TEST_F(BlendModelLoadTests, BlendMaterials_RejectsNonMaterialAndTruncatedMaterialBlocks)
{
    constexpr uint64_t kTruncatedMaterialAddress = 0x7000;
    SyntheticBlendId truncatedMaterialId{};
    CopyFixedIdName(truncatedMaterialId.Name, "MATruncated");

    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAValid",
         .Red = 0.1f,
         .Green = 0.8f,
         .Blue = 0.3f,
         .Alpha = 0.6f,
         .BlendMethod = kBlendMethodBlend},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    options.ExtraBlocks.push_back(MakeStructBlock(
        kMaterialBlockCode, kIdStructIndex, kTruncatedMaterialAddress,
        std::vector<SyntheticBlendId>{truncatedMaterialId}));
    // Slot 0 points to the Mesh datablock (code ME, not MA);
    // slot 1 points to a truncated MA block (smaller than Blender::Material);
    // slot 2 points to the valid MA Material block.
    options.MeshSlotAddressOverrides = {
        {0u, kMeshAddress},
        {1u, kTruncatedMaterialAddress},
    };

    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {-1, -1, 0}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("invalid_material_targets.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 3u);
    ASSERT_EQ(materials.size(), 2u);
    EXPECT_EQ(meshes[0].MaterialIndex, meshes[1].MaterialIndex);
    EXPECT_EQ(materials[meshes[0].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(materials[meshes[0].MaterialIndex].AlphaMode, AlphaMode::Opaque);
    EXPECT_EQ(materials[meshes[2].MaterialIndex].Name, "Valid");
    EXPECT_EQ(materials[meshes[2].MaterialIndex].AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(materials[meshes[2].MaterialIndex].DiffuseColor[3], 0.6f);
}

TEST_F(BlendModelLoadTests, BlendMaterials_RejectsWrongStructTypeAndUnconvertedMaterialCodeBlocks)
{
    constexpr uint64_t kWrongStructMaterialAddress = 0x7200;
    constexpr uint64_t kUnconvertedMaterialAddress = 0x7400;
    constexpr size_t kUnconvertedBlockBytes = 1024;
    constexpr size_t kLinkBytes = 2 * sizeof(uint64_t);

    // A converted Mesh struct stored under block code MA (len = sizeof(Blender::Mesh) >= sizeof(Blender::Material)).
    SyntheticBlendMesh impostorMesh{};
    CopyFixedIdName(impostorMesh.Id.Name, "MAImpostorMesh");

    // A Link pointer-array block stored under block code MA (copied verbatim without BLK_CONVERTED).
    std::vector<unsigned char> unconvertedBytes(kUnconvertedBlockBytes, 'X');
    unconvertedBytes.back() = 0;
    TestFiles::DataBlock unconvertedBlock;
    unconvertedBlock.Code = kMaterialBlockCode;
    unconvertedBlock.StructIndex = kLinkStructIndex;
    unconvertedBlock.Count = static_cast<uint32_t>(kUnconvertedBlockBytes / kLinkBytes);
    unconvertedBlock.Address = kUnconvertedMaterialAddress;
    unconvertedBlock.Bytes = std::move(unconvertedBytes);

    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAValid",
         .Red = 0.1f,
         .Green = 0.8f,
         .Blue = 0.3f,
         .Alpha = 0.6f,
         .BlendMethod = kBlendMethodBlend},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    options.ExtraBlocks.push_back(MakeStructBlock(
        kMaterialBlockCode, kMeshStructIndex, kWrongStructMaterialAddress,
        std::vector<SyntheticBlendMesh>{impostorMesh}));
    options.ExtraBlocks.push_back(std::move(unconvertedBlock));
    // Slot 0 points to a converted MA block whose struct type is Mesh;
    // slot 1 points to an unconverted MA Link block;
    // slot 2 is empty (forces DefaultMaterial);
    // slot 3 points to the valid MA Material block.
    options.MeshSlotAddressOverrides = {
        {0u, kWrongStructMaterialAddress},
        {1u, kUnconvertedMaterialAddress},
    };

    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {-1, -1, -1, 0}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("impostor_material_blocks.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 4u);
    EXPECT_EQ(materials[meshes[0].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(materials[meshes[1].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(materials[meshes[2].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(meshes[0].MaterialIndex, meshes[2].MaterialIndex);
    EXPECT_EQ(meshes[1].MaterialIndex, meshes[2].MaterialIndex);
    ASSERT_EQ(materials.size(), 2u);
    EXPECT_EQ(materials[meshes[2].MaterialIndex].AlphaMode, AlphaMode::Opaque);
    EXPECT_EQ(materials[meshes[3].MaterialIndex].Name, "Valid");
    EXPECT_EQ(materials[meshes[3].MaterialIndex].AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(materials[meshes[3].MaterialIndex].DiffuseColor[3], 0.6f);
}

TEST_F(BlendModelLoadTests, BlendMaterials_ObjectLinkedSlotsOverrideMeshSlots)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAMeshMat0", .Red = 0.2f, .Green = 0.2f, .Blue = 0.2f, .BlendMethod = kBlendMethodSolid},
        {.IdName = "MAMeshMat1", .Red = 0.2f, .Green = 0.6f, .Blue = 0.2f, .BlendMethod = kBlendMethodSolid},
        {.IdName = "MAObjectGlass",
         .Red = 0.2f,
         .Green = 0.4f,
         .Blue = 0.9f,
         .Alpha = 0.4f,
         .BlendMethod = kBlendMethodBlend},
    };
    SyntheticBlendBuildOptions options;
    options.Version = "400";
    options.IncludeObject = true;
    options.ObjectTotCol = 3;
    options.ObjectMatbits = {1, 0, 1};
    options.ObjectSlotMaterialIndices = {2, 2, -1};

    const Vector<uint8> bytes = BuildSyntheticMaterialBlend(specs, {0, 1, 0}, options);
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("object_linked_slots.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));

    const auto& meshes = asset->GetMeshes();
    const auto& materials = asset->GetMaterials();
    ASSERT_EQ(meshes.size(), 3u);
    ASSERT_EQ(materials.size(), 3u);

    const ImportedMaterialData& slot0 = materials[meshes[0].MaterialIndex];
    EXPECT_EQ(slot0.Name, "ObjectGlass");
    EXPECT_EQ(slot0.AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(slot0.DiffuseColor[2], 0.9f);
    EXPECT_FLOAT_EQ(slot0.DiffuseColor[3], 0.4f);

    const ImportedMaterialData& slot1 = materials[meshes[1].MaterialIndex];
    EXPECT_EQ(slot1.Name, "MeshMat1");
    EXPECT_EQ(slot1.AlphaMode, AlphaMode::Opaque);
    EXPECT_FLOAT_EQ(slot1.DiffuseColor[1], 0.6f);

    const ImportedMaterialData& slot2 = materials[meshes[2].MaterialIndex];
    EXPECT_EQ(slot2.Name, "DefaultMaterial");
    EXPECT_EQ(slot2.AlphaMode, AlphaMode::Opaque);
}

TEST_F(BlendModelLoadTests, BlendMaterials_Pre280ReadsLegacyAlphaField)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MALegacyGlass",
         .Red = 0.4f,
         .Green = 0.5f,
         .Blue = 0.6f,
         .Alpha = 0.95f,
         .LegacyAlpha = 0.25f,
         .BlendMethod = kBlendMethodBlend},
    };

    SyntheticBlendBuildOptions legacyOptions;
    legacyOptions.Version = "279";
    const Vector<uint8> legacyBytes = BuildSyntheticMaterialBlend(specs, {0}, legacyOptions);
    const auto legacyAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("legacy_279.blend"));
    ASSERT_TRUE(legacyAsset->LoadFromData(legacyBytes));
    ASSERT_EQ(legacyAsset->GetMaterials().size(), 1u);
    EXPECT_EQ(legacyAsset->GetMaterials()[0].Name, "LegacyGlass");
    EXPECT_EQ(legacyAsset->GetMaterials()[0].AlphaMode, AlphaMode::Blend);
    EXPECT_FLOAT_EQ(legacyAsset->GetMaterials()[0].DiffuseColor[3], 0.25f);

    SyntheticBlendBuildOptions modernOptions;
    modernOptions.Version = "280";
    const Vector<uint8> modernBytes = BuildSyntheticMaterialBlend(specs, {0}, modernOptions);
    const auto modernAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("modern_280.blend"));
    ASSERT_TRUE(modernAsset->LoadFromData(modernBytes));
    ASSERT_EQ(modernAsset->GetMaterials().size(), 1u);
    EXPECT_FLOAT_EQ(modernAsset->GetMaterials()[0].DiffuseColor[3], 0.95f);
}

TEST_F(BlendModelLoadTests, BlendMaterials_ShortMaterialPointerArraysResolveOutOfBoundsToDefault)
{
    const std::vector<SyntheticBlendMaterialSpec> specs = {
        {.IdName = "MAObjectFirst",
         .AlphaThreshold = 0.25f,
         .BlendMethod = kBlendMethodClip},
        {.IdName = "MAMeshFirst",
         .Alpha = 0.45f,
         .BlendMethod = kBlendMethodBlend},
    };

    // Mesh claims 3 material slots while Mesh::mat holds only 1 pointer.
    SyntheticBlendBuildOptions shortMeshOptions;
    shortMeshOptions.Version = "400";
    shortMeshOptions.MeshTotColOverride = 3;
    const Vector<uint8> shortMeshBytes = BuildSyntheticMaterialBlend(specs, {1}, shortMeshOptions);
    const auto shortMeshAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("short_mesh_mat.blend"));
    ASSERT_TRUE(shortMeshAsset->LoadFromData(shortMeshBytes));
    ASSERT_EQ(shortMeshAsset->GetMeshCount(), 3u);
    ASSERT_EQ(shortMeshAsset->GetMaterials().size(), 2u);
    EXPECT_EQ(shortMeshAsset->GetMaterials()[shortMeshAsset->GetMeshes()[0].MaterialIndex].Name, "MeshFirst");
    EXPECT_EQ(shortMeshAsset->GetMaterials()[shortMeshAsset->GetMeshes()[0].MaterialIndex].AlphaMode,
              AlphaMode::Blend);
    EXPECT_EQ(shortMeshAsset->GetMeshes()[1].MaterialIndex, shortMeshAsset->GetMeshes()[2].MaterialIndex);
    EXPECT_EQ(shortMeshAsset->GetMaterials()[shortMeshAsset->GetMeshes()[1].MaterialIndex].Name, "DefaultMaterial");
    EXPECT_EQ(shortMeshAsset->GetMaterials()[shortMeshAsset->GetMeshes()[1].MaterialIndex].AlphaMode,
              AlphaMode::Opaque);

    // Object claims 3 material slots with a 2-byte matbits block and a 1-pointer Object::mat array.
    SyntheticBlendBuildOptions shortObjectOptions;
    shortObjectOptions.Version = "400";
    shortObjectOptions.MeshTotColOverride = 3;
    shortObjectOptions.IncludeObject = true;
    shortObjectOptions.ObjectTotCol = 3;
    shortObjectOptions.ObjectMatbits = {1, 1};
    shortObjectOptions.ObjectSlotMaterialIndices = {0};
    const Vector<uint8> shortObjectBytes = BuildSyntheticMaterialBlend(specs, {1}, shortObjectOptions);
    const auto shortObjectAsset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("short_object_mat.blend"));
    ASSERT_TRUE(shortObjectAsset->LoadFromData(shortObjectBytes));
    ASSERT_EQ(shortObjectAsset->GetMeshCount(), 3u);
    ASSERT_EQ(shortObjectAsset->GetMaterials().size(), 2u);
    EXPECT_EQ(shortObjectAsset->GetMaterials()[shortObjectAsset->GetMeshes()[0].MaterialIndex].Name, "ObjectFirst");
    EXPECT_EQ(shortObjectAsset->GetMaterials()[shortObjectAsset->GetMeshes()[0].MaterialIndex].AlphaMode,
              AlphaMode::Mask);
    EXPECT_FLOAT_EQ(shortObjectAsset->GetMaterials()[shortObjectAsset->GetMeshes()[0].MaterialIndex].AlphaCutoff,
                    0.25f);
    EXPECT_EQ(shortObjectAsset->GetMeshes()[1].MaterialIndex, shortObjectAsset->GetMeshes()[2].MaterialIndex);
    EXPECT_EQ(shortObjectAsset->GetMaterials()[shortObjectAsset->GetMeshes()[1].MaterialIndex].Name,
              "DefaultMaterial");
}

TEST_F(BlendModelLoadTests, BlendSkeletonAndAction_RestPoseMatricesAndEulerRotationMatchEngineMath)
{
    constexpr float kTolerance = 1e-4f;
    constexpr float kHalfSqrt2 = 0.70710678f;

    ::GameEngine::Engine::Renderer::ClipStore::Instance().ClearForTest();
    const Vector<uint8> bytes = BuildSyntheticSkeletonAndActionBlend();
    const auto asset = std::make_shared<ModelAsset>(GUID::Generate(), fs::path("synthetic_rig.blend"));
    ASSERT_TRUE(asset->LoadFromData(bytes));
    ASSERT_NE(asset->GetSkeletonId(), 0u);

    auto& skeletonStore = ::GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const auto* skeleton = skeletonStore.Get(asset->GetSkeletonId());
    ASSERT_NE(skeleton, nullptr);
    ASSERT_EQ(skeleton->BoneCount, 2u);
    ASSERT_EQ(skeleton->Parent.size(), 2u);
    EXPECT_EQ(skeleton->Parent[0], -1);
    EXPECT_EQ(skeleton->Parent[1], 0);
    EXPECT_EQ(skeleton->BoneNames[0], "Root");
    EXPECT_EQ(skeleton->BoneNames[1], "Child");

    const Mathematics::Matrix4x4 rootBind =
        Mathematics::Matrix4x4::FromColumnMajor(skeleton->BindPose.data());
    const Mathematics::Matrix4x4 rootInverseBind =
        Mathematics::Matrix4x4::FromColumnMajor(skeleton->InverseBind.data());
    const Mathematics::Matrix4x4 childBind =
        Mathematics::Matrix4x4::FromColumnMajor(skeleton->BindPose.data() + 16);
    const Mathematics::Matrix4x4 childInverseBind =
        Mathematics::Matrix4x4::FromColumnMajor(skeleton->InverseBind.data() + 16);
    const Mathematics::Matrix4x4 childLocal =
        Mathematics::Matrix4x4::FromColumnMajor(skeleton->RestLocalMatrix.data() + 16);

    ExpectMatrixNear(rootBind * rootInverseBind, Mathematics::Matrix4x4::Identity(), kTolerance);
    ExpectMatrixNear(childBind * childInverseBind, Mathematics::Matrix4x4::Identity(), kTolerance);
    ExpectMatrixNear(rootBind * childLocal, childBind, kTolerance);

    // Root rest TRS in engine space: translation (-1, 3, 2), +90 deg about +Y, unit scale.
    EXPECT_NEAR(skeleton->RestTranslation[0], -1.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestTranslation[1], 3.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestTranslation[2], 2.0f, kTolerance);
    ExpectQuatEquivalent(
        Mathematics::Quaternion(skeleton->RestRotation[3], skeleton->RestRotation[0],
                                skeleton->RestRotation[1], skeleton->RestRotation[2]),
        Mathematics::Quaternion(kHalfSqrt2, 0.0f, kHalfSqrt2, 0.0f),
        kTolerance);
    EXPECT_NEAR(skeleton->RestScale[0], 1.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestScale[1], 1.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestScale[2], 1.0f, kTolerance);

    // Child local rest TRS relative to Root: translation (-4, 2, 0), -90 deg about +X, scale 2.
    EXPECT_NEAR(skeleton->RestTranslation[3], -4.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestTranslation[4], 2.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestTranslation[5], 0.0f, kTolerance);
    ExpectQuatEquivalent(
        Mathematics::Quaternion(skeleton->RestRotation[7], skeleton->RestRotation[4],
                                skeleton->RestRotation[5], skeleton->RestRotation[6]),
        Mathematics::Quaternion(kHalfSqrt2, -kHalfSqrt2, 0.0f, 0.0f),
        kTolerance);
    EXPECT_NEAR(skeleton->RestScale[3], 2.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestScale[4], 2.0f, kTolerance);
    EXPECT_NEAR(skeleton->RestScale[5], 2.0f, kTolerance);

    // Action Euler ZXY (pi/2, pi/3, pi/4) converted to engine space on Child.
    ASSERT_TRUE(asset->HasAnimations());
    ASSERT_EQ(asset->GetAnimationNames().size(), 1u);
    EXPECT_EQ(asset->GetAnimationNames()[0], "Twist");
    ASSERT_EQ(asset->GetEmbeddedClipGuids().size(), 1u);

    auto& clipStore = ::GameEngine::Engine::Renderer::ClipStore::Instance();
    const uint32 clipIndex = clipStore.GetIndexIfPresent(asset->GetEmbeddedClipGuids()[0]);
    ASSERT_NE(clipIndex, 0u);
    const auto clip = clipStore.Get(clipIndex);
    ASSERT_NE(clip, nullptr);
    ASSERT_EQ(clip->GetChannels().size(), 1u);

    const auto& channel = clip->GetChannels()[0];
    EXPECT_EQ(channel.boneIndex, 1u);
    EXPECT_EQ(channel.path, GameEngine::Animation::AnimPath::Rotation);
    ASSERT_EQ(channel.keys.size(), 1u);
    const auto& key = channel.keys[0];
    ExpectQuatEquivalent(
        Mathematics::Quaternion(key.rotation[3], key.rotation[0], key.rotation[1], key.rotation[2]),
        Mathematics::Quaternion(0.70105738f, -0.70105738f, -0.09229596f, 0.09229596f),
        kTolerance);
}

// Coordinate-system sanity: every loaded mesh's vertex bounds must be finite
// (no NaN/Inf), and the conversion must produce a non-degenerate AABB. The
// FBX path's most common importer-bug signature is a collapsed AABB at origin
// with NaN tails; this test fires the same gate on the Blender path.
TEST_F(BlendModelLoadTests, CoordinateConversion_BoundsAreFinite)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << file.string();

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);
    ASSERT_GT(result.asset->GetMeshCount(), 0u);

    float modelMin[3], modelMax[3];
    result.asset->GetBoundingBox(modelMin, modelMax);
    for (int c = 0; c < 3; ++c)
    {
        EXPECT_TRUE(std::isfinite(modelMin[c])) << "model min[" << c << "] non-finite";
        EXPECT_TRUE(std::isfinite(modelMax[c])) << "model max[" << c << "] non-finite";
        EXPECT_LE(modelMin[c], modelMax[c]) << "model AABB inverted on axis " << c;
    }

    // Per-mesh sanity.
    const auto& meshes = result.asset->GetMeshes();
    bool foundNonTrivialMesh = false;
    for (const auto& m : meshes)
    {
        if (m.Vertices.empty()) continue;
        for (int c = 0; c < 3; ++c)
        {
            EXPECT_TRUE(std::isfinite(m.MinBounds[c])) << "mesh '" << m.Name << "' min[" << c << "] non-finite";
            EXPECT_TRUE(std::isfinite(m.MaxBounds[c])) << "mesh '" << m.Name << "' max[" << c << "] non-finite";
        }
        for (const auto& v : m.Vertices)
        {
            for (int c = 0; c < 3; ++c)
                ASSERT_TRUE(std::isfinite(v.Position[c]))
                    << "mesh '" << m.Name << "' has non-finite vertex position[" << c << "]";
        }
        // Ellie's body mesh is at human scale; expect bounds to span more
        // than a single millimetre in at least one axis. This catches a
        // unit-conversion bug that collapses everything to origin.
        const float spanX = m.MaxBounds[0] - m.MinBounds[0];
        const float spanY = m.MaxBounds[1] - m.MinBounds[1];
        const float spanZ = m.MaxBounds[2] - m.MinBounds[2];
        if (spanX > 0.001f || spanY > 0.001f || spanZ > 0.001f)
            foundNonTrivialMesh = true;
    }
    EXPECT_TRUE(foundNonTrivialMesh)
        << "All meshes collapsed to a sub-mm AABB — coordinate conversion almost certainly broken";
}

// Coord conversion direction sanity: verifies that the imported mesh's AABB
// is consistent with the (-x, z, y) similarity. We pick the smallest sample
// (pendulum) which uses the legacy mvert/mloop/mpoly path so the conversion
// goes through the canonical helper unchanged. The signature: Blender's +Z
// is up, engine's +Y is up — so a tall thin object should have its Y axis
// span be the largest after conversion (was the largest Z-span before).
TEST_F(BlendModelLoadTests, CoordinateConversion_PendulumYAxisIsTallest)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path file = m_SamplesRoot
        / "anim-fund-rigs" / "animation_fundamental_rigs_release_01" / "pendulum.blend";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "pendulum.blend not present; skipping.";

    const auto result = LoadModelDirect(file);
    ASSERT_TRUE(result.ok);
    ASSERT_GT(result.asset->GetMeshCount(), 0u);

    float minB[3], maxB[3];
    result.asset->GetBoundingBox(minB, maxB);
    const float spanX = maxB[0] - minB[0];
    const float spanY = maxB[1] - minB[1];
    const float spanZ = maxB[2] - minB[2];

    // Pendulum is a tall, thin pendulum rig — its Blender Z axis (height) is
    // by construction the biggest. After (-x, z, y) the engine Y axis should
    // dominate. (Allow small tolerance — there may be a base+armature in the
    // model that adds X/Z spread beyond the pendulum stem itself.)
    EXPECT_GE(spanY, spanX * 0.5f) << "pendulum Y span (" << spanY << ") should be comparable-or-larger than X (" << spanX << ")";
    EXPECT_GE(spanY, spanZ * 0.5f) << "pendulum Y span (" << spanY << ") should be comparable-or-larger than Z (" << spanZ << ")";

    std::printf("[BlendModelLoadTests] pendulum AABB span (X,Y,Z) = (%.3f, %.3f, %.3f)\n",
                spanX, spanY, spanZ);
    std::fflush(stdout);
}

// Auto-import smoke test: when ModelAsset::PostLoad runs (with an
// AssetManager wired so SkeletonProfile resolves), an armature-bearing
// .blend keeps its humanoid rig on the model and writes no rig file.
//
// The Phase 11 PostLoad path is gated on AssetManager::GetThreadCurrent()
// returning non-null (so raw test-harness loads don't auto-write sidecars
// next to source assets). To exercise PostLoad, this test wires a minimal
// AssetManager with the editor mount + the .blend's directory as a project
// source, then loads via LoadAssetAsync (which runs through the asset thread).
TEST_F(BlendModelLoadTests, EllieAnimation_AutoImport_WritesNoRigFile)
{
    if (!m_HasSamples) GTEST_SKIP() << "Tests/BlendSamples not fetched; skipping.";

    const fs::path repoRoot = StagedRoot();
    const fs::path file = m_SamplesRoot
        / "ellie" / "asset-demo-bundle-4.0-ellie-animation"
        / "ellie_animation" / "ellie_animation.blend";
    const fs::path profilePath = repoRoot
        / "Assets" / "SkeletonProfiles" / "HumanoidStandard.profile.json";
    std::error_code ec;
    if (!fs::exists(file, ec)) GTEST_SKIP() << "Sample missing: " << file.string();
    if (!fs::exists(profilePath, ec)) GTEST_SKIP() << "HumanoidStandard profile missing.";

    const fs::path sidecar = SidecarFor(file);
    if (fs::exists(sidecar, ec)) fs::remove(sidecar, ec);

    auto manager = std::make_unique<AssetManager>();
    ASSERT_TRUE(manager->Initialize());

    AssetSourceDesc projectSrc;
    projectSrc.Alias = std::string(kAssetSourceAliasProject);
    projectSrc.Root = file.parent_path();
    projectSrc.DerivedIdentity = true;
    projectSrc.Priority = 100;
    ASSERT_TRUE(manager->RegisterSource(projectSrc));

    AssetSourceDesc editorSrc;
    editorSrc.Alias = std::string(kAssetSourceAliasEditor);
    editorSrc.Root = repoRoot / "Apps" / "Editor" / "Assets";
    editorSrc.DerivedIdentity = true;
    editorSrc.Priority = 50;
    ASSERT_TRUE(manager->RegisterSource(editorSrc));

    const GUID guid = manager->ResolveAssetGuid(file);
    ASSERT_FALSE(guid.IsNull());
    auto fut = manager->LoadAssetAsync(guid);
    auto asset = fut.get();
    auto model = std::dynamic_pointer_cast<ModelAsset>(asset);
    ASSERT_NE(model, nullptr);
    ASSERT_EQ(model->GetState(), AssetState::Loaded);

    // The model keeps its rig and writes no file. The auto-import coverage gate (80% of canonical
    // bones matched) may fail for non-standard rigs, so a missing rig is not a failure here.
    EXPECT_FALSE(fs::exists(sidecar, ec)) << "a model load wrote a rig file";
    std::printf("[BlendModelLoadTests] rig kept on the model: %s\n", model->GetHumanoidRig() ? "yes" : "no");
    std::fflush(stdout);

    manager->Shutdown();
}

} // namespace
