// glTF import refusals and channel mapping: what the loader accepts before any accessor is read
// (cgltf_validate and the byteStride and extent limits it misses, extensionsRequired, buffers shorter
// than they declare), how morph targets, base attributes and indices import through the sparse unpack
// and what it refuses, the per-file budget on the arrays that primitives and clip channels sharing an
// accessor size, which animation channel paths the glTF clip path keeps, and which nodes a skin's
// skeleton counts, which key selects each node, which objects' extras a model keeps within its bounds,
// what an animation's clip schema sets on its clip and when it is refused, what a material's emission
// imports as, and where each node that draws a shared mesh places it. Every document is built here; none
// is licensed content.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "AnimationClipSchema.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ImportedMaterialCache.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelExtras.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipMorphTargetsTable.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "AssetCore/GUID.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "EngineLogCapture.h"
#include "FileSystem/SharedFileRead.h"
#include "GltfAccessorUnpack.h"
#include "GltfAllocationBudget.h"
#include "GltfTestFiles.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Mathematics/Vector3.h"
#include "MeshWindingSummary.h"
#include "UnitCubeFaces.h"
#include "ModelAssetFbxTestAccess.h"
#include "ModelAssetLoadGltf.h"
#include "StagedTestPaths.h"
#include "UndrivenMorphDefaults.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"

#include <cgltf.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

using Animation::AnimChannel;
using Animation::AnimationClip;
using Animation::AnimationClipSettings;
using Animation::AnimationEvent;
using Animation::AnimInterp;
using Animation::AnimPath;
using Animation::ClipTranslationMode;

Vector<uint8> Bytes(std::string_view json)
{
    return Vector<uint8>(json.begin(), json.end());
}

// A triangle whose one material is `materialJson`, beside one image and one texture over it.
std::string TriangleWithMaterial(std::string_view materialJson)
{
    return std::string(R"({
  "asset": {"version": "2.0"},
  "extensionsUsed": ["KHR_materials_emissive_strength"],
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]}],
  "materials": [)") + std::string(materialJson) + R"(],
  "images": [{"uri": "data:image/png;base64,AA=="}],
  "textures": [{"source": 0}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
}

// The one material `materialJson` imports as.
ImportedMaterialData ImportOnlyMaterial(std::string_view materialJson)
{
    ModelAsset asset(GUID::Generate(), "emission.gltf");
    EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(TriangleWithMaterial(materialJson)),
                                                  FbxLoaderOptions{}));
    EXPECT_EQ(asset.GetMaterials().size(), 1u);
    return asset.GetMaterials().empty() ? ImportedMaterialData{} : asset.GetMaterials()[0];
}

void ExpectEmissiveColor(const ImportedMaterialData& material, float r, float g, float b)
{
    EXPECT_FLOAT_EQ(material.EmissiveColor[0], r);
    EXPECT_FLOAT_EQ(material.EmissiveColor[1], g);
    EXPECT_FLOAT_EQ(material.EmissiveColor[2], b);
}

struct ModelLoad
{
    bool Loaded = false;
    std::vector<std::string> Lines;
    ModelExtras Extras;
};

// Loads `json` as `name` through the glTF loader with default import options, capturing the
// engine's warnings and errors.
ModelLoad LoadModel(std::string_view json, const std::filesystem::path& name)
{
    ModelLoad result;
    ModelAsset asset(GUID::Generate(), name);
    {
        TestLog::ScopedEngineLogCapture capture(&result.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        result.Loaded = ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{});
        Logger::Log::Flush();
    }
    result.Extras = *asset.GetExtras();
    return result;
}

// Loads `json` as `name` through the glTF loader with default import options; its only mesh.
Mesh LoadOnlyMesh(std::string_view json, const std::filesystem::path& name)
{
    ModelAsset asset(GUID::Generate(), name);
    EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
    EXPECT_EQ(asset.GetMeshCount(), 1u);
    return asset.GetMeshCount() == 1u ? asset.GetMesh(0) : Mesh{};
}

// A triangle on node 0 of root nodes that carry `names`; an empty name gives a node with no name.
std::string TriangleOnNamedNodes(const std::vector<std::string>& names)
{
    std::string nodes;
    std::string sceneNodes;
    for (size_t index = 0; index < names.size(); ++index)
    {
        std::vector<std::string> members;
        if (index == 0)
            members.push_back(R"("mesh": 0)");
        if (!names[index].empty())
            members.push_back(R"("name": ")" + names[index] + "\"");
        nodes += (index > 0 ? ",{" : "{") + Join(members, ", ") + "}";
        sceneNodes += (index > 0 ? "," : "") + std::to_string(index);
    }
    return R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [)" + sceneNodes + R"(]}],
  "nodes": [)" + nodes + R"(],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
}

// The node skeleton of `json` imported as `name`.
const Animation::SkeletonData& ImportNodeSkeleton(ModelAsset& asset, std::string_view json)
{
    EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
    static const Animation::SkeletonData kNoSkeleton;
    const auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(asset.GetSkeletonId());
    EXPECT_NE(skeleton, nullptr);
    return skeleton ? *skeleton : kNoSkeleton;
}

// A triangle on node 0 at the bottom of a reversed parent chain of `depth` nodes: node i is the
// parent of node i - 1 and the scene's root is the last node. About 20 bytes of JSON a node.
std::string TriangleUnderParentChain(size_t depth)
{
    std::string nodes = R"({"mesh": 0})";
    nodes.reserve(depth * 20);
    for (size_t index = 1; index < depth; ++index)
        nodes += R"(,{"children": [)" + std::to_string(index - 1) + "]}";
    return R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [)" + std::to_string(depth - 1) + R"(]}],
  "nodes": [)" + nodes + R"(],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
}

// Three float positions (1,0,0), (0,1,0), (0,0,1), then one u16 sparse index (3, two bytes of
// padding) and one float sparse value: the sparse index equals the accessor's count.
constexpr std::string_view kSparseIndexPastCount = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{
    "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
    "min": [0, 0, 0], "max": [1, 1, 1],
    "sparse": {"count": 1,
               "indices": {"bufferView": 1, "componentType": 5123},
               "values": {"bufferView": 2}}
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 12}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AwAAAAAAoEAAAKBAAACgQA=="}]
})";

// Six positions declared over a 36-byte buffer that holds three: the accessor runs past the end of
// its buffer view and of the loaded buffer.
constexpr std::string_view kAccessorPastBufferView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 6, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A valid triangle whose file requires two extensions the engine does not implement and one it
// does.
constexpr std::string_view kRequiresUnimplementedExtensions = R"({
  "asset": {"version": "2.0"},
  "extensionsUsed": ["EXT_meshopt_compression", "KHR_mesh_quantization", "KHR_draco_mesh_compression"],
  "extensionsRequired": ["EXT_meshopt_compression", "KHR_mesh_quantization", "KHR_draco_mesh_compression"],
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// Positions (1,0,0), (0,1,0), (0,0,1) stored as SHORT, eight bytes apart, under
// KHR_mesh_quantization.
constexpr std::string_view kRequiresMeshQuantization = R"({
  "asset": {"version": "2.0"},
  "extensionsUsed": ["KHR_mesh_quantization"],
  "extensionsRequired": ["KHR_mesh_quantization"],
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5122, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 24, "byteStride": 8}],
  "buffers": [{"byteLength": 24, "uri": "data:application/octet-stream;base64,AQAAAAAAAAAAAAEAAAAAAAAAAAABAAAA"}]
})";

// A valid triangle whose file uses, without requiring, one extension the engine ignores and two it
// implements.
constexpr std::string_view kUsesOptionalExtensions = R"({
  "asset": {"version": "2.0"},
  "extensionsUsed": ["KHR_materials_dispersion", "KHR_materials_sheen", "MSFT_lod"],
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// A skin of three joints whose inverseBindMatrices accessor holds one identity matrix, the last 64
// bytes of the buffer.
constexpr std::string_view kSkinShortOfInverseBindMatrices = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"mesh": 0, "skin": 0}, {"name": "Hip", "children": [2]}, {"name": "Spine", "children": [3]},
            {"name": "Head"}],
  "skins": [{"joints": [1, 2, 3], "inverseBindMatrices": 1}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 1, "type": "MAT4"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 64}],
  "buffers": [{"byteLength": 100, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AACAPwAAAAAAAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAACAPw=="}]
})";

// A triangle under node "Lens", whose matrix has the projective bottom row 0, 0, 0.5, 1.
constexpr std::string_view kProjectiveNodeMatrix = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Lens", "mesh": 0, "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0.5, 0, 0, 0, 1]}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// "Body" is skinned to "Hip", "Spine" and "Head" under "Armature", listed in the skin as Head, Hip,
// Spine. "HipSocket", "ArmatureProp" and "Camera" are nodes the skin never reaches.
constexpr std::string_view kSkinWithDecorationNodes = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1, 7]}],
  "nodes": [{"name": "Body", "mesh": 0, "skin": 0}, {"name": "Armature", "children": [2, 6]},
            {"name": "Hip", "children": [3, 5]}, {"name": "Spine", "children": [4]}, {"name": "Head"},
            {"name": "HipSocket"}, {"name": "ArmatureProp"}, {"name": "Camera"}],
  "skins": [{"joints": [4, 2, 3]}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// "Mover" translates over four keys. A second channel names no node and samples four key times into
// one translation, the last 12 bytes of the buffer.
constexpr std::string_view kNodelessChannelClip = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Mover"}],
  "animations": [{
    "name": "Slide",
    "samplers": [{"input": 0, "output": 1, "interpolation": "LINEAR"},
                 {"input": 0, "output": 2, "interpolation": "LINEAR"}],
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}},
                 {"sampler": 1, "target": {"path": "translation"}}]
  }],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 4, "type": "SCALAR", "min": [0], "max": [3]},
    {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 1, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 16},
                  {"buffer": 0, "byteOffset": 16, "byteLength": 48},
                  {"buffer": 0, "byteOffset": 64, "byteLength": 12}],
  "buffers": [{"byteLength": 76, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAABAAABAQAAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAEAAAAAAAAAAAAAAQEAAAAAAAAAAAAAAEEEAABBBAAAQQQ=="}]
})";

// "Body" carries a one-target morph mesh; the animation drives its weights and translates "Mover".
constexpr std::string_view kWeightsAndTranslationClip = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"name": "Body", "mesh": 0}, {"name": "Mover"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}],
              "weights": [0]}],
  "animations": [{
    "name": "Blink",
    "samplers": [{"input": 2, "output": 3, "interpolation": "LINEAR"},
                 {"input": 2, "output": 4, "interpolation": "LINEAR"}],
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "weights"}},
                 {"sampler": 1, "target": {"node": 1, "path": "translation"}}]
  }],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 2, "type": "SCALAR", "min": [0], "max": [1]},
    {"bufferView": 3, "componentType": 5126, "count": 2, "type": "SCALAR"},
    {"bufferView": 4, "componentType": 5126, "count": 2, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 72, "byteLength": 8},
                  {"buffer": 0, "byteOffset": 80, "byteLength": 8},
                  {"buffer": 0, "byteOffset": 88, "byteLength": 24}],
  "buffers": [{"byteLength": 112, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAD8AAAAAAAAAAAAAAD8AAAAAAAAAAAAAAD8AAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAA=="}]
})";

// A quad (positions (0,0,0), (1,0,0), (1,1,0), (0,1,0), normals +Z) with three morph targets named
// through extras.targetNames, default weights 0.25, 0.5, 0.75:
// - "Smile": POSITION sparse without a bufferView, vertex 1 += (0, 0.5, 0), vertex 3 += (0.25, 0, 0);
// - "Blink": POSITION with neither a bufferView nor a sparse block, so every delta is zero;
// - "Frown": POSITION dense, vertex 2 += (0, -0.5, 0.125); NORMAL sparse, vertex 2 += (0, 0.25, -0.25);
//   TANGENT sparse, vertex 0 += (0.125, 0, 0), vertex 2 += (0, 0.5, 0).
constexpr std::string_view kThreeSparseMorphTargets = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{
    "primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1}, "indices": 2,
                    "targets": [{"POSITION": 3}, {"POSITION": 4}, {"POSITION": 5, "NORMAL": 6, "TANGENT": 7}]}],
    "weights": [0.25, 0.5, 0.75],
    "extras": {"targetNames": ["Smile", "Blink", "Frown"]}
  }],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5123, "count": 6, "type": "SCALAR"},
    {"componentType": 5126, "count": 4, "type": "VEC3",
     "sparse": {"count": 2, "indices": {"bufferView": 3, "componentType": 5123}, "values": {"bufferView": 4}}},
    {"componentType": 5126, "count": 4, "type": "VEC3"},
    {"bufferView": 5, "componentType": 5126, "count": 4, "type": "VEC3"},
    {"componentType": 5126, "count": 4, "type": "VEC3",
     "sparse": {"count": 1, "indices": {"bufferView": 6, "componentType": 5123}, "values": {"bufferView": 7}}},
    {"componentType": 5126, "count": 4, "type": "VEC3",
     "sparse": {"count": 2, "indices": {"bufferView": 8, "componentType": 5123}, "values": {"bufferView": 9}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 48},
                  {"buffer": 0, "byteOffset": 48, "byteLength": 48},
                  {"buffer": 0, "byteOffset": 96, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 108, "byteLength": 4},
                  {"buffer": 0, "byteOffset": 112, "byteLength": 24},
                  {"buffer": 0, "byteOffset": 136, "byteLength": 48},
                  {"buffer": 0, "byteOffset": 184, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 188, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 200, "byteLength": 4},
                  {"buffer": 0, "byteOffset": 204, "byteLength": 24}],
  "buffers": [{"byteLength": 228, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAACAPwAAgD8AAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAABAAIAAAACAAMAAQADAAAAAAAAAAA/AAAAAAAAgD4AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAC/AAAAPgAAAAAAAAAAAAAAAAIAAAAAAAAAAACAPgAAgL4AAAIAAAAAPgAAAAAAAAAAAAAAAAAAAD8AAAAA"}]
})";

// A triangle whose one morph target reads its POSITION deltas from a buffer with no uri, which holds
// no data once the buffers load.
constexpr std::string_view kMorphTargetInUnloadedBuffer = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 1, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"},
              {"byteLength": 36}]
})";

// A triangle with one morph target whose POSITION accessor has a dense base of zeros in a view with
// byteStride 16 and a sparse block: u16 indices 0 and 2, values (1, 0, 0) and (0, 1, 0) tightly
// packed in the last 24 bytes of the buffer.
constexpr std::string_view kSparseMorphBesideAStridedView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3",
     "sparse": {"count": 2, "indices": {"bufferView": 2, "componentType": 5123}, "values": {"bufferView": 3}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 48, "byteStride": 16},
                  {"buffer": 0, "byteOffset": 84, "byteLength": 4},
                  {"buffer": 0, "byteOffset": 88, "byteLength": 24}],
  "buffers": [{"byteLength": 112, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAA=="}]
})";

// A triangle whose POSITION view declares byteStride STRIDE; TriangleWithPositionStride fills it in.
constexpr std::string_view kTriangleWithPositionStride = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36, "byteStride": STRIDE}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}]
})";

// `json` with its one `placeholder` replaced by `value`.
std::string ReplacePlaceholder(std::string_view json, std::string_view placeholder, std::string_view value)
{
    std::string filled(json);
    filled.replace(filled.find(placeholder), placeholder.size(), value);
    return filled;
}

std::string TriangleWithPositionStride(std::string_view stride)
{
    return ReplacePlaceholder(kTriangleWithPositionStride, "STRIDE", stride);
}

// One vertex whose morph target's POSITION view declares byteStride 1 GiB, with a sparse block of two
// u8 indices (0, 0).
constexpr std::string_view kMorphViewWithAGibibyteStride = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 1, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 1, "type": "VEC3",
     "sparse": {"count": 2, "indices": {"bufferView": 2, "componentType": 5121}, "values": {"bufferView": 3}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 12, "byteLength": 12, "byteStride": 1073741824},
                  {"buffer": 0, "byteOffset": 24, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 28, "byteLength": 24}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAA=="}]
})";

// A triangle whose POSITION accessor declares 2^62 + 1 elements four bytes apart in a 36-byte view:
// offset + stride * (count - 1) + 12, the extent cgltf_validate compares with the view, wraps to 12.
constexpr std::string_view kPositionCountWrappingItsExtent = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 4611686018427387905, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36, "byteStride": 4}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}]
})";

// A triangle whose morph target is a sparse block of 2^62 entries, u32 indices in a 4-byte view and
// VEC3 values in a 12-byte view: both sizes cgltf_validate compares with the views wrap to 0.
constexpr std::string_view kSparseCountWrappingItsExtent = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"componentType": 5126, "count": 3, "type": "VEC3",
     "sparse": {"count": 4611686018427387904, "indices": {"bufferView": 1, "componentType": 5125},
                "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 4},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 12}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAgD8AAAAAAAAAAA=="}]
})";

// A triangle in a 52-byte buffer whose morph target is a sparse block of ENTRIES u32 indices and VEC3
// values, in buffer views of INDEX_BYTES and VALUE_BYTES bytes that start inside the buffer and run
// past its end; SparseViewsPastTheirBuffer fills them in.
constexpr std::string_view kSparseViewsPastTheirBuffer = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"componentType": 5126, "count": 3, "type": "VEC3",
     "sparse": {"count": ENTRIES, "indices": {"bufferView": 1, "componentType": 5125}, "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": INDEX_BYTES},
                  {"buffer": 0, "byteOffset": 40, "byteLength": VALUE_BYTES}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAAAAAA=="}]
})";

std::string SparseViewsPastTheirBuffer(size_t entries)
{
    const std::string entriesText = std::to_string(entries);
    const std::string withEntries = ReplacePlaceholder(kSparseViewsPastTheirBuffer, "ENTRIES", entriesText);
    const std::string withIndices = ReplacePlaceholder(withEntries, "INDEX_BYTES", std::to_string(entries * 4u));
    return ReplacePlaceholder(withIndices, "VALUE_BYTES", std::to_string(entries * 12u));
}

// A triangle whose morph target's POSITION accessor is VEC4: sparse, one u16 index 2 and one value
// (1, 2, 3, 4).
constexpr std::string_view kMorphTargetOfFourComponents = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"componentType": 5126, "count": 3, "type": "VEC4",
     "sparse": {"count": 1, "indices": {"bufferView": 1, "componentType": 5123}, "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 16}],
  "buffers": [{"byteLength": 56, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAgAAAAAAgD8AAABAAABAQAAAgEA="}]
})";

// A triangle whose POSITION accessor reads (0,0,0), (1,0,0), (0,1,0) from its buffer view and carries a
// sparse block: one u16 index 2 and one value (0, 0, 1).
constexpr std::string_view kSparsePositionOverABufferView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{
    "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1],
    "sparse": {"count": 1, "indices": {"bufferView": 1, "componentType": 5123}, "values": {"bufferView": 2}}
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 12}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAgAAAAAAAAAAAAAAAACAPw=="}]
})";

// A triangle whose POSITION accessor has no buffer view: a sparse block of u8 indices 1 and 2 and values
// (1, 0, 0) and (0, 1, 0) over zeros.
constexpr std::string_view kSparsePositionWithoutABufferView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{
    "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0],
    "sparse": {"count": 2, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 4, "byteLength": 24}],
  "buffers": [{"byteLength": 28, "uri": "data:application/octet-stream;base64,AQIAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAA=="}]
})";

// A triangle (0,0,0), (1,0,0), (0,1,0) with two sparse attributes:
// - NORMAL: (0, 0, 1) for every vertex in its buffer view, and u16 index 1 with value (0, 1, 0);
// - TEXCOORD_0: no buffer view, and u16 index 2 with value (0.5, 0.25).
constexpr std::string_view kSparseNormalAndTexcoord = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3",
     "sparse": {"count": 1, "indices": {"bufferView": 2, "componentType": 5123}, "values": {"bufferView": 3}}},
    {"componentType": 5126, "count": 3, "type": "VEC2",
     "sparse": {"count": 1, "indices": {"bufferView": 4, "componentType": 5123}, "values": {"bufferView": 5}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 72, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 76, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 88, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 92, "byteLength": 8}],
  "buffers": [{"byteLength": 100, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AQAAAAAAAAAAAIA/AAAAAAIAAAAAAAA/AACAPg=="}]
})";

// A triangle whose JOINTS_0 accessor (u8 VEC4) reads (1, 0, 0, 0) for every vertex from its buffer view
// and carries a sparse block: one u16 index 1 and one value (2, 3, 0, 0).
constexpr std::string_view kSparseJoints = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "JOINTS_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5121, "count": 3, "type": "VEC4",
     "sparse": {"count": 1, "indices": {"bufferView": 2, "componentType": 5123}, "values": {"bufferView": 3}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 48, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 52, "byteLength": 4}],
  "buffers": [{"byteLength": 56, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAQAAAAEAAAABAAAAAQAAAAIDAAA="}]
})";

// A quad (0,0,0), (1,0,0), (1,1,0), (0,1,0) whose u16 indices read 0, 1, 2, 0, 0, 0 from their buffer
// view and carry a sparse block: u8 indices 4 and 5, values 2 and 3.
constexpr std::string_view kSparseIndices = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR",
     "sparse": {"count": 2, "indices": {"bufferView": 2, "componentType": 5121}, "values": {"bufferView": 3}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 48},
                  {"buffer": 0, "byteOffset": 48, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 60, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 64, "byteLength": 4}],
  "buffers": [{"byteLength": 68, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAACAPwAAgD8AAAAAAAAAAAAAgD8AAAAAAAABAAIAAAAAAAAABAUAAAIAAwA="}]
})";

// A triangle whose u16 indices read 0, 1, 2 from their buffer view and carry a sparse block that sets
// index 2 to vertex 3, past the three vertices.
constexpr std::string_view kSparseIndexPastTheVertices = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR",
     "sparse": {"count": 1, "indices": {"bufferView": 2, "componentType": 5123}, "values": {"bufferView": 3}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 6},
                  {"buffer": 0, "byteOffset": 44, "byteLength": 2},
                  {"buffer": 0, "byteOffset": 48, "byteLength": 2}],
  "buffers": [{"byteLength": 50, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAACAAAAAwA="}]
})";

// A triangle whose TEXCOORD_0 accessor is VEC3.
constexpr std::string_view kTexcoordOfThreeComponents = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36}],
  "buffers": [{"byteLength": 72, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}]
})";

// A triangle with an RGB float COLOR_0: (1, 0, 0), (0, 0.5, 0), (0, 0, 0.25).
constexpr std::string_view kColor0RgbFloat = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36}],
  "buffers": [{"byteLength": 72, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAAAAAAAAAAAD8AAAAAAAAAAAAAAAAAAIA+"}]
})";

// A triangle with an RGBA normalized UNSIGNED_BYTE COLOR_0: (255, 0, 0, 255), (0, 128, 0, 51), (0, 0, 255, 0).
constexpr std::string_view kColor0RgbaNormalizedBytes = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5121, "normalized": true, "count": 3, "type": "VEC4"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 12}],
  "buffers": [{"byteLength": 48, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA/wAA/wCAADMAAP8A"}]
})";

// A triangle whose COLOR_0 accessor is VEC2, which glTF does not allow for a colour.
constexpr std::string_view kColor0OfTwoComponents = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 24}],
  "buffers": [{"byteLength": 60, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAAAACAPwAAgD8AAIA/"}]
})";

// Two triangles of one mesh that each carry COLOR_0 (1, 0, 0), (0, 0.5, 0), (0, 0, 0.25) and a different COLOR_1
// (0, 1, 1), (1, 0, 1), (1, 1, 0): COLOR_1 is not read.
constexpr std::string_view kColor1OnTwoPrimitives = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1, "COLOR_1": 2}},
                             {"attributes": {"POSITION": 0, "COLOR_0": 1, "COLOR_1": 2}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 72, "byteLength": 36}],
  "buffers": [{"byteLength": 108, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAAAAAAAAAAAD8AAAAAAAAAAAAAAAAAAIA+AAAAAAAAgD8AAIA/AACAPwAAAAAAAIA/AACAPwAAgD8AAAAA"}]
})";

// A triangle whose COLOR_0 is UNSIGNED_BYTE without "normalized", which glTF does not allow for a colour.
constexpr std::string_view kColor0BytesNotNormalized = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5121, "count": 3, "type": "VEC4"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 12}],
  "buffers": [{"byteLength": 48, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA/wAA/wCAADMAAP8A"}]
})";

// A triangle whose NORMAL accessor reads from a buffer with no uri, which holds no data once the
// buffers load.
constexpr std::string_view kNormalInUnloadedBuffer = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 1, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"},
              {"byteLength": 36}]
})";

// A triangle whose u32 index accessor has no buffer view and declares 2^40 elements: a sparse block
// of one u8 index 0 and one value 0 over zeros.
constexpr std::string_view kSparseIndicesWithoutAViewOfAHugeCount = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"componentType": 5125, "count": 1099511627776, "type": "SCALAR",
     "sparse": {"count": 1, "indices": {"bufferView": 1, "componentType": 5121}, "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 4}],
  "buffers": [{"byteLength": 44, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAA="}]
})";

// A mesh whose POSITION accessor has no buffer view and declares 2^40 elements: a sparse block of one
// u8 index 0 and one value (1, 0, 0) over zeros.
constexpr std::string_view kSparsePositionWithoutAViewOfAHugeCount = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{
    "componentType": 5126, "count": 1099511627776, "type": "VEC3", "min": [0, 0, 0], "max": [1, 0, 0],
    "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 4, "byteLength": 12}],
  "buffers": [{"byteLength": 16, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAA=="}]
})";

// A triangle whose u32 index accessor (INDEX_COUNT elements) and a VEC3 accessor no primitive reads
// (OTHER_COUNT elements) have neither a buffer view nor a sparse block, so the loader reads neither;
// AccessorsWithoutAView fills the counts in.
constexpr std::string_view kAccessorsWithoutAView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]},
    {"componentType": 5125, "count": INDEX_COUNT, "type": "SCALAR"},
    {"componentType": 5126, "count": OTHER_COUNT, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

std::string AccessorsWithoutAView(size_t indexCount, size_t otherCount)
{
    const std::string withIndices = ReplacePlaceholder(kAccessorsWithoutAView, "INDEX_COUNT", std::to_string(indexCount));
    return ReplacePlaceholder(withIndices, "OTHER_COUNT", std::to_string(otherCount));
}

// A mesh whose one primitive reads one accessor, u32 with 2^26 + 1 elements and neither a buffer view
// nor a sparse block, as both its indices and its TEXCOORD_1.
constexpr std::string_view kIndicesAlsoReadAsAnAttribute = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"TEXCOORD_1": 0}, "indices": 0}]}],
  "accessors": [{"componentType": 5125, "count": 67108865, "type": "SCALAR"}]
})";

// "Mover" translates over 2^40 keys whose time and translation accessors have no buffer view.
constexpr std::string_view kClipOfAHugeKeyCountWithoutAView = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Mover"}],
  "animations": [{
    "name": "Slide",
    "samplers": [{"input": 0, "output": 1, "interpolation": "LINEAR"}],
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]
  }],
  "accessors": [
    {"componentType": 5126, "count": 1099511627776, "type": "SCALAR", "min": [0], "max": [0]},
    {"componentType": 5126, "count": 1099511627776, "type": "VEC3"}
  ]
})";

// `json` with every `placeholder` replaced by `value`.
std::string ReplaceEveryPlaceholder(std::string_view json, std::string_view placeholder, std::string_view value)
{
    std::string filled(json);
    for (size_t at = filled.find(placeholder); at != std::string::npos;
         at = filled.find(placeholder, at + value.size()))
        filled.replace(at, placeholder.size(), value);
    return filled;
}

// `count` copies of `item`, comma-separated.
std::string Repeated(size_t count, std::string_view item)
{
    std::string items;
    for (size_t i = 0; i < count; ++i)
        items += std::string(i == 0 ? "" : ", ") + std::string(item);
    return items;
}

// One mesh whose PRIMITIVES all read one POSITION accessor of COUNT elements without a buffer view:
// a sparse block of one u8 index 0 and one value (1, 0, 0) over zeros.
constexpr std::string_view kPrimitivesSharingASparsePosition = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [PRIMITIVES]}],
  "accessors": [{
    "componentType": 5126, "count": COUNT, "type": "VEC3", "min": [0, 0, 0], "max": [1, 0, 0],
    "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}
  }],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 4, "byteLength": 12}],
  "buffers": [{"byteLength": 16, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAA=="}]
})";

// `primitiveCount` primitives sharing kPrimitivesSharingASparsePosition's POSITION of `count` elements.
std::string PrimitivesSharingASparsePosition(size_t primitiveCount, size_t count)
{
    const std::string json = ReplacePlaceholder(kPrimitivesSharingASparsePosition, "PRIMITIVES",
                                                Repeated(primitiveCount, R"({"attributes": {"POSITION": 0}})"));
    return ReplacePlaceholder(json, "COUNT", std::to_string(count));
}

// One mesh whose PRIMITIVES all read one dense POSITION accessor of 65536 zero vertices: 786 432 bytes
// of buffer, written as ZEROS, a data URI of 1 048 576 base64 characters.
constexpr std::string_view kPrimitivesSharingAZeroedPosition = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [PRIMITIVES]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 65536, "type": "VEC3",
                 "min": [0, 0, 0], "max": [0, 0, 0]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 786432}],
  "buffers": [{"byteLength": 786432, "uri": "data:application/octet-stream;base64,ZEROS"}]
})";

constexpr size_t kZeroedPositionVertices = 65536;

std::string PrimitivesSharingAZeroedPosition(size_t primitiveCount)
{
    constexpr size_t kBase64CharactersPerThreeBytes = 4;
    const std::string zeros(kZeroedPositionVertices * 12u / 3u * kBase64CharactersPerThreeBytes, 'A');
    const std::string json = ReplacePlaceholder(kPrimitivesSharingAZeroedPosition, "PRIMITIVES",
                                                Repeated(primitiveCount, R"({"attributes": {"POSITION": 0}})"));
    return ReplacePlaceholder(json, "ZEROS", zeros);
}

// One mesh whose PRIMITIVES all read three float positions and one u32 index accessor of COUNT elements
// without a buffer view: a sparse block of one u8 index 0 and one value 0 over zeros.
constexpr std::string_view kPrimitivesSharingSparseIndices = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [PRIMITIVES]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"componentType": 5125, "count": COUNT, "type": "SCALAR",
     "sparse": {"count": 1, "indices": {"bufferView": 1, "componentType": 5121}, "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 4}],
  "buffers": [{"byteLength": 44, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAA="}]
})";

std::string PrimitivesSharingSparseIndices(size_t primitiveCount, size_t count)
{
    const std::string json =
        ReplacePlaceholder(kPrimitivesSharingSparseIndices, "PRIMITIVES",
                           Repeated(primitiveCount, R"({"attributes": {"POSITION": 0}, "indices": 1})"));
    return ReplacePlaceholder(json, "COUNT", std::to_string(count));
}

// One mesh whose PRIMITIVES all read a POSITION and a float VEC4 accessor of COUNT elements each, both
// without a buffer view: sparse blocks of one u8 index 0 over zeros, with the values (1, 0, 0) and
// (1, 0, 0, 0).
constexpr std::string_view kPrimitivesSharingASparseVec4 = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [PRIMITIVES]}],
  "accessors": [
    {"componentType": 5126, "count": COUNT, "type": "VEC3", "min": [0, 0, 0], "max": [1, 0, 0],
     "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}},
    {"componentType": 5126, "count": COUNT, "type": "VEC4",
     "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 2}}}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 4, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 16, "byteLength": 16}],
  "buffers": [{"byteLength": 32, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAA="}]
})";

// kPrimitivesSharingASparseVec4 with `primitiveCount` primitives that read its VEC4 accessor as
// `attribute`, such as WEIGHTS_0 or COLOR_0.
std::string PrimitivesSharingASparseVec4(std::string_view attribute, size_t primitiveCount, size_t count)
{
    const std::string primitive = R"({"attributes": {"POSITION": 0, ")" + std::string(attribute) + R"(": 1}})";
    const std::string json =
        ReplacePlaceholder(kPrimitivesSharingASparseVec4, "PRIMITIVES", Repeated(primitiveCount, primitive));
    return ReplaceEveryPlaceholder(json, "COUNT", std::to_string(count));
}

// One primitive whose POSITION accessor of COUNT elements has no buffer view (a sparse block of one u8
// index 0 and one value (1, 0, 0) over zeros), and whose TARGETS all read one POSITION delta accessor of
// COUNT elements with neither a buffer view nor a sparse block.
constexpr std::string_view kMorphTargetsSharingAnAccessor = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [TARGETS]}]}],
  "accessors": [
    {"componentType": 5126, "count": COUNT, "type": "VEC3", "min": [0, 0, 0], "max": [1, 0, 0],
     "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}},
    {"componentType": 5126, "count": COUNT, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 1},
                  {"buffer": 0, "byteOffset": 4, "byteLength": 12}],
  "buffers": [{"byteLength": 16, "uri": "data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAA=="}]
})";

std::string MorphTargetsSharingAnAccessor(size_t targetCount, size_t count)
{
    const std::string json =
        ReplacePlaceholder(kMorphTargetsSharingAnAccessor, "TARGETS", Repeated(targetCount, R"({"POSITION": 1})"));
    return ReplaceEveryPlaceholder(json, "COUNT", std::to_string(count));
}

// ANIMATIONS that each translate NODES, one channel each; every channel reads sampler 0 of its
// animation, whose time and translation accessors have KEY_COUNT elements and no buffer view.
constexpr std::string_view kAnimationsSharingASampler = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [ROOTS]}],
  "nodes": [NODES],
  "animations": [ANIMATIONS],
  "accessors": [
    {"componentType": 5126, "count": KEY_COUNT, "type": "SCALAR", "min": [0], "max": [0]},
    {"componentType": 5126, "count": KEY_COUNT, "type": "VEC3"}
  ]
})";

// `animationCount` animations named "Slide" of `channelCount` channels, one per node, all reading one
// sampler of `keyCount` keys without a buffer view.
std::string AnimationsSharingASampler(size_t animationCount, size_t channelCount, size_t keyCount)
{
    std::string roots;
    std::string nodes;
    std::string channels;
    for (size_t i = 0; i < channelCount; ++i)
    {
        const std::string separator = i == 0 ? "" : ", ";
        const std::string index = std::to_string(i);
        roots += separator + index;
        nodes += separator + R"({"name": "Mover)" + index + R"("})";
        channels += separator + R"({"sampler": 0, "target": {"node": )" + index + R"(, "path": "translation"}})";
    }
    const std::string animation =
        R"({"name": "Slide", "samplers": [{"input": 0, "output": 1, "interpolation": "LINEAR"}], "channels": [)" +
        channels + "]}";
    std::string json = ReplacePlaceholder(kAnimationsSharingASampler, "ROOTS", roots);
    json = ReplacePlaceholder(json, "NODES", nodes);
    json = ReplacePlaceholder(json, "ANIMATIONS", Repeated(animationCount, animation));
    return ReplaceEveryPlaceholder(json, "KEY_COUNT", std::to_string(keyCount));
}

// Extras as the documents below write them: their spacing, key order and escapes are the file's, so a
// read-back equal to these is the file's bytes.
constexpr std::string_view kSceneExtras = R"({"faction": "north"})";
constexpr std::string_view kNodeExtras = R"({ "socket" : [0.5, 1, -2] })";
constexpr std::string_view kMeshExtras = R"({"regions":"head \"torso\""})";
constexpr std::string_view kMaterialExtras = R"({"tint":  [1, 0.5, 0.25]})";
constexpr std::string_view kAnimationExtras = R"({"events": [{"frame": 19, "name": "hit"}]})";

// Scene "Stage", node "Body" with the triangle mesh "BodyMesh" of material "Skin", node "Plain" with no
// extras, and animation "Walk" translating "Body"; every object but "Plain" carries the extras above.
std::string ExtrasOnEveryObjectKind()
{
    return std::string(R"({"asset": {"version": "2.0"}, "scene": 0,
  "scenes": [{"name": "Stage", "nodes": [0, 1], "extras": )") + std::string(kSceneExtras) + R"(}],
  "nodes": [{"name": "Body", "mesh": 0, "extras": )" + std::string(kNodeExtras) + R"(}, {"name": "Plain"}],
  "meshes": [{"name": "BodyMesh", "primitives": [{"attributes": {"POSITION": 0}, "material": 0}],
              "extras": )" + std::string(kMeshExtras) + R"(}],
  "materials": [{"name": "Skin", "extras": )" + std::string(kMaterialExtras) + R"(}],
  "animations": [{"name": "Walk",
                  "samplers": [{"input": 1, "output": 0, "interpolation": "LINEAR"}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
                  "extras": )" + std::string(kAnimationExtras) + R"(}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "SCALAR", "min": [0], "max": [1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 12}],
  "buffers": [{"byteLength": 48, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAD8AAIA/"}]
})";
}

// An extras object of exactly `bytes` bytes (at least 8): {"b":"xx...x"}.
std::string ExtrasBlockOf(size_t bytes)
{
    constexpr std::string_view kOpen = R"({"b":")";
    constexpr std::string_view kClose = R"("})";
    return std::string(kOpen) + std::string(bytes - kOpen.size() - kClose.size(), 'x') + std::string(kClose);
}

// Node 0 holds the triangle mesh and no extras; nodes "Block1", "Block2", ... follow it, one per entry of
// `blocks`, each with those extras.
std::string NodesWithExtras(const std::vector<std::string>& blocks)
{
    std::string nodes = R"({"mesh": 0})";
    for (size_t block = 0; block < blocks.size(); ++block)
        nodes += R"(, {"name": "Block)" + std::to_string(block + 1) + R"(", "extras": )" + blocks[block] + "}";
    return R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
  "nodes": [)" + nodes + R"(],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
}

constexpr std::string_view kBinaryNodeExtras = R"({"glbNode" : true})";
constexpr std::string_view kBinaryMeshExtras = R"({"glbMesh": [1, 2, 3], "s": "a\"b"})";
constexpr std::string_view kBinarySecondMeshExtras = R"({"last": "mesh"})";

// A GLB whose node "N" holds mesh "M"; meshes "M" and "M2" share the triangle in the BIN chunk. The node and
// both meshes carry the extras above; a mesh's extras are read at cgltf's offsets into the JSON chunk.
std::string BinaryGltfWithMeshExtras()
{
    const std::string json =
        std::string(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"name":"N","mesh":0,"extras":)") +
        std::string(kBinaryNodeExtras) +
        R"(}],"meshes":[{"name":"M","primitives":[{"attributes":{"POSITION":0}}],"extras":)" +
        std::string(kBinaryMeshExtras) + R"(},{"name":"M2","primitives":[{"attributes":{"POSITION":0}}],"extras":)" +
        std::string(kBinarySecondMeshExtras) +
        R"(}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,1]}],)"
        R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36}],"buffers":[{"byteLength":36}]})";
    const float positions[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    return TestFiles::BinaryGltf(json, std::string(reinterpret_cast<const char*>(positions), sizeof(positions)));
}

// Two nodes named "Socket", then two unnamed nodes, each with extras, and a mesh also named "Socket".
constexpr std::string_view kExtrasUnderSharedNames = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1, 2, 3]}],
  "nodes": [{"name": "Socket", "mesh": 0, "extras": {"first": 1}},
            {"name": "Socket", "extras": {"second": 2}},
            {"extras": {"unnamed": 1}},
            {"extras": {"unnamed": 2}}],
  "meshes": [{"name": "Socket", "primitives": [{"attributes": {"POSITION": 0}}], "extras": {"mesh": 1}}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

// The positions of the vertices of `mesh`, three floats each.
Vector<float> VertexPositions(const Mesh& mesh)
{
    Vector<float> positions;
    for (const Vertex& vertex : mesh.Vertices)
        positions.insert(positions.end(), vertex.Position, vertex.Position + 3);
    return positions;
}

// A GLB whose animation "Swing" translates node "Mover" over eleven keys a tenth of a second apart, so the clip
// is sampled at 10 frames per second and lasts one second, with `extras` as the animation's extras.
std::string SwingClipWithExtras(std::string_view extras)
{
    constexpr size_t kKeys = 11u;
    constexpr float kFramesPerSecond = 10.0f;
    return TestFiles::ClipGlb(kKeys, kFramesPerSecond, extras);
}

// A clip schema that sets only `"loop": false`, then a vendor key whose arrays nest the extras `levels` levels
// deep in all, the extras object itself being the first.
std::string ClipExtrasNested(size_t levels)
{
    return R"({"clip": {"schemaVersion": 1, "loop": false}, "vendor": )" + std::string(levels - 1u, '[') +
           std::string(levels - 1u, ']') + "}";
}

// A clip schema that sets only `"loop": false`, then a vendor string padding the extras to exactly `bytes` bytes.
std::string ClipExtrasOf(size_t bytes)
{
    constexpr std::string_view kOpen = R"({"clip": {"schemaVersion": 1, "loop": false}, "pad": ")";
    constexpr std::string_view kClose = R"("})";
    return std::string(kOpen) + std::string(bytes - kOpen.size() - kClose.size(), 'x') + std::string(kClose);
}

struct ClipLoad
{
    std::unique_ptr<AnimationClip> Clip;
    bool Loaded = false;
    std::vector<std::string> Lines;
};

// Loads `bytes` as the clip `name`, capturing the engine's warnings and errors.
ClipLoad LoadClip(std::string_view bytes, const std::filesystem::path& name)
{
    ClipLoad result;
    result.Clip = std::make_unique<AnimationClip>(GUID::Generate(), name);
    {
        TestLog::ScopedEngineLogCapture capture(&result.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        result.Loaded = result.Clip->LoadFromData(Bytes(bytes));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(result.Lines, "sink is live"), 1u);
    return result;
}

// Expects `load` to hold Swing's one channel and no settings or events: its clip schema was refused.
void ExpectLoadedWithoutItsSchema(const ClipLoad& load)
{
    ASSERT_TRUE(load.Loaded);
    EXPECT_EQ(load.Clip->GetChannels().size(), 1u);
    EXPECT_FALSE(load.Clip->GetSettings().Loop.has_value());
    EXPECT_TRUE(load.Clip->GetEventTrack().GetEvents().empty());
}

// The time of `frame` at `framesPerSecond` as an export stores it: the quotient rounded to a 32-bit float.
float KeyTime(size_t frame, double framesPerSecond)
{
    return static_cast<float>(static_cast<double>(frame) / framesPerSecond);
}

// A translation channel of "Mover" keyed `keys` times at `framesPerSecond`, from time 0.
AnimChannel ChannelKeyedAt(size_t keys, double framesPerSecond)
{
    AnimChannel channel{};
    channel.targetName = "Mover";
    channel.path = AnimPath::Translation;
    channel.keys.reserve(keys);
    for (size_t key = 0; key < keys; ++key)
    {
        Animation::AnimKeyframe keyframe{};
        keyframe.time = KeyTime(key, framesPerSecond);
        channel.keys.push_back(keyframe);
    }
    return channel;
}

// A translation channel of "Mover" with two keys, at 0 and at `endTime`.
AnimChannel ChannelEndingAt(float endTime)
{
    AnimChannel channel = ChannelKeyedAt(2u, 1.0);
    channel.keys[1].time = endTime;
    return channel;
}

// A clip schema with one event, "e", at `frame`.
std::string ClipEventAt(size_t frame)
{
    return R"({"clip": {"schemaVersion": 1, "events": [{"frame": )" + std::to_string(frame) + R"(, "name": "e"}]}})";
}

// A clip schema that sets only `"loop": false`, then `arrays` empty arrays, one after another, as members of the
// extras object (`inVendorObject` false) or of a "vendor" object inside it.
std::string ClipExtrasWithSiblingArrays(size_t arrays, bool inVendorObject)
{
    std::string members;
    for (size_t array = 0; array < arrays; ++array)
        members += R"(, "a)" + std::to_string(array) + R"(": [])";
    const std::string clip = R"({"clip": {"schemaVersion": 1, "loop": false})";
    if (!inVendorObject)
        return clip + members + "}";
    return clip + R"(, "vendor": {"first": 0)" + members + "}}";
}

// A clip schema that sets only `"loop": false`, then a vendor key whose objects nest the extras `levels` levels deep
// in all, the extras object itself being the first.
std::string ClipExtrasNestedInObjects(size_t levels)
{
    std::string extras = R"({"clip": {"schemaVersion": 1, "loop": false}, "vendor": )";
    for (size_t level = 1; level < levels; ++level)
        extras += R"({"k": )";
    extras += "1";
    return extras + std::string(levels - 1u, '}') + "}";
}

// What ReadClipSchema made of one extras block.
struct SchemaRead
{
    std::string Refusal;
    AnimationClipSettings Settings;
    Animation::AnimationEventTrack Events;
};

// Reads `extras` as the extras of a clip of `channels` lasting `duration` seconds; by default Swing's one channel,
// keyed ten times a second for one second.
SchemaRead ReadSchema(std::string_view extras, const std::vector<AnimChannel>& channels = {ChannelKeyedAt(11u, 10.0)},
                      float duration = 1.0f)
{
    SchemaRead read;
    read.Refusal = ReadClipSchema(extras, channels, duration, read.Settings, read.Events);
    return read;
}

// Expects `clip` to hold no clip settings and no events.
void ExpectNoSettingsOrEvents(const AnimationClip& clip)
{
    EXPECT_FALSE(clip.GetSettings().Loop.has_value());
    EXPECT_FALSE(clip.GetSettings().Speed.has_value());
    EXPECT_TRUE(clip.GetEventTrack().GetEvents().empty());
}

} // namespace

TEST(GltfImport, SparseIndexPastAccessorCountIsRefused)
{
    const ModelLoad load = LoadModel(kSparseIndexPastCount, "sparse_index_past_count.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "sparse_index_past_count.gltf");
    EXPECT_NE(refusal.find("data_too_short"), std::string::npos) << refusal;
}

TEST(GltfImport, AccessorPastItsBufferViewIsRefused)
{
    const ModelLoad load = LoadModel(kAccessorPastBufferView, "accessor_past_view.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "accessor_past_view.gltf");
    EXPECT_NE(refusal.find("data_too_short"), std::string::npos) << refusal;
}

TEST(GltfImport, ExternalBuffersShareOneFileWithIndependentDeclaredLengths)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-shared-buffer-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const float positions[] = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f, 9.0f};
    std::ofstream(root / "shared.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
    const auto json = Bytes(R"({"asset": {"version": "2.0"},
  "buffers": [{"byteLength": 12, "uri": "shared.bin"}, {"byteLength": 24, "uri": "./shared.bin"}],
  "bufferViews": [{"buffer": 0, "byteLength": 12}, {"buffer": 1, "byteOffset": 12, "byteLength": 12}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 1, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 1, "type": "VEC3"}]})");
    const auto document = OpenGltfDocument(json, root / "shared.gltf", nullptr);
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    ASSERT_TRUE(document);
    ASSERT_EQ(document->buffers_count, 2u);
    EXPECT_EQ(document->buffers[0].size, 12u);
    EXPECT_EQ(document->buffers[1].size, 24u);
    EXPECT_EQ(document->buffers[0].data, document->buffers[1].data);
    for (size_t accessor = 0; accessor < 2; ++accessor) {
        float position[3]{};
        ASSERT_TRUE(cgltf_accessor_read_float(&document->accessors[accessor], 0, position, 3));
        for (size_t component = 0; component < 3; ++component)
            EXPECT_FLOAT_EQ(position[component], positions[accessor * 3 + component]);
    }
}

// A buffer's URI names its file with its JSON escapes decoded, then its percent escapes, in the load and in the list
// of files that the dependency scan and the export read. A data URI names no file.
TEST(GltfImport, ABufferUriWithAJsonEscapeNamesItsFile)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-escaped-buffer-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path bufferFile = root / PathFromUtf8("Caf\xC3\xA9 one.bin");
    const float positions[] = {7.0f, 8.0f, 9.0f};
    std::ofstream(bufferFile, std::ios::binary).write(reinterpret_cast<const char*>(positions), sizeof(positions));
    const auto json = Bytes(R"({"asset": {"version": "2.0"},
  "buffers": [{"byteLength": 12, "uri": "Caf\u00e9%20one.bin"},
              {"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}],
  "bufferViews": [{"buffer": 0, "byteLength": 12}, {"buffer": 1, "byteLength": 12}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 1, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 1, "type": "VEC3"}]})");
    std::string parseFailure;
    const std::optional<GltfFileReferences> references =
        ReadGltfFileReferences(json, root / "escaped.gltf", parseFailure);
    std::string refusal;
    const auto document = OpenGltfDocument(json, root / "escaped.gltf", &refusal);
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    ASSERT_TRUE(references) << parseFailure;
    ASSERT_EQ(references->BufferFiles.size(), 1u);
    EXPECT_EQ(references->BufferFiles[0], bufferFile.lexically_normal());
    ASSERT_TRUE(document) << refusal;
    const float expected[2][3] = {{7.0f, 8.0f, 9.0f}, {1.0f, 0.0f, 0.0f}};
    for (size_t accessor = 0; accessor < 2; ++accessor) {
        float position[3]{};
        ASSERT_TRUE(cgltf_accessor_read_float(&document->accessors[accessor], 0, position, 3));
        for (size_t component = 0; component < 3; ++component)
            EXPECT_FLOAT_EQ(position[component], expected[accessor][component]);
    }
}

TEST(GltfImport, SmallExternalBuffersKeepOnlyOneDeclaredPrefixOfALargeFile)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-buffer-prefix-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root / "sub");
    {
        const Vector<uint8> fileBytes(1024u * 1024u, 0x5a);
        std::ofstream(root / "shared.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(fileBytes.data()), fileBytes.size());
    }
    const auto json = Bytes(R"({"asset": {"version": "2.0"}, "buffers": [
  {"byteLength": 4, "uri": "shared.bin"}, {"byteLength": 16, "uri": "./shared.bin"},
  {"byteLength": 64, "uri": "sub/../shared.bin"}, {"byteLength": 32, "uri": "%73hared.bin"},
  {"byteLength": 8, "uri": "shared.bin"}, {"byteLength": 12, "uri": "./shared.bin"}]})");
    auto loaded = OpenGltfDocument(json, root / "prefix.gltf", nullptr);
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    // Moving the document keeps the shared bytes alive after the source file has gone.
    auto document = std::move(loaded);
    ASSERT_TRUE(document);
    ASSERT_EQ(document->buffers_count, 6u);
    const size_t declared[] = {4, 16, 64, 32, 8, 12};
    for (size_t index = 0; index < document->buffers_count; ++index) {
        const auto& buffer = document->buffers[index];
        EXPECT_EQ(buffer.size, declared[index]);
        ASSERT_NE(buffer.data, nullptr);
        EXPECT_EQ(buffer.data, document->buffers[0].data);
        const auto* bytes = static_cast<const uint8*>(buffer.data);
        EXPECT_EQ(bytes[0], 0x5a);
        EXPECT_EQ(bytes[declared[index] - 1], 0x5a);
    }
    const auto& backing = document.get_deleter().ExternalBuffers;
    ASSERT_TRUE(backing);
    ASSERT_EQ(backing->size(), 1u);
    EXPECT_EQ(backing->begin()->second.Size(), 64u);
    
}

// Inside a decode, the bytes the load's steps read for a glTF's external buffer and image are the only
// copy: every document opened on the file views the buffer's bytes, and the model takes the image's. A second image
// that names the same file copies the first's.
TEST(GltfImport, DecodeViewsTheExternalBufferAndTakesTheImageItWasHanded)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-decode-inputs-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(root / "triangle.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
    const Vector<uint8> image = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
    std::ofstream(root / "albedo.png", std::ios::binary)
        .write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    const auto json = Bytes(R"({"asset": {"version": "2.0"},
  "buffers": [{"byteLength": 36, "uri": "triangle.bin"}],
  "bufferViews": [{"buffer": 0, "byteLength": 36}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],
  "images": [{"uri": "albedo.png"}, {"uri": "albedo.png"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "nodes": [{"mesh": 0}], "scenes": [{"nodes": [0]}], "scene": 0})");
    const auto model = root / "triangle.gltf";

    // The files as a load's steps name and read them for the decode (ModelAsset::NextLoadStep): the buffer by
    // its lexically normal path, the image by its path beside the model.
    AssetDecodeInputFiles files;
    const String bufferFile = (root / "triangle.bin").lexically_normal().generic_string();
    const String imageFile = ExternalGltfImageFile(model, "albedo.png").generic_string();
    for (const AssetDecodeInput& input : {AssetDecodeInput{PathFromUtf8(bufferFile), 36},
                                          AssetDecodeInput{PathFromUtf8(imageFile), std::nullopt}}) {
        ByteBuffer bytes;
        ASSERT_TRUE(TakeAssetDecodeInputFile(input, bytes)) << input.Path;
        files.Files.emplace(input.Path.generic_string(), std::move(bytes));
    }
    const uint8* bufferBytes = files.Files.at(bufferFile)->Data();
    const uint8* imageBytes = files.Files.at(imageFile)->Data();

    {
        const ScopedAssetDecodeInputFiles published(&files);
        const GltfDocument document = OpenGltfDocument(json, model, nullptr);
        ASSERT_TRUE(document);
        EXPECT_EQ(document->buffers[0].data, bufferBytes) << "the document copied the buffer it was handed";
        EXPECT_TRUE(document.get_deleter().ExternalBuffers->empty());
        const GltfDocument reopened = OpenGltfDocument(json, model, nullptr);
        ASSERT_TRUE(reopened);
        EXPECT_EQ(reopened->buffers[0].data, bufferBytes) << "a document opened again did not view the same bytes";

        ModelAsset asset(GUID::Generate(), model);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, json, FbxLoaderOptions{}));
        ASSERT_EQ(asset.GetEmbeddedImages().size(), 2u);
        const ByteBuffer& first = asset.GetEmbeddedImages()[0].Data;
        const ByteBuffer& second = asset.GetEmbeddedImages()[1].Data;
        EXPECT_EQ(first.Data(), imageBytes) << "the model copied the image it was handed";
        EXPECT_EQ(Vector<uint8>(first.begin(), first.end()), image);
        EXPECT_EQ(Vector<uint8>(second.begin(), second.end()), image);
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

TEST(GltfImport, ExternalBufferShorterThanDeclaredIsRefused)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-import-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path modelPath = root / "short_buffer.gltf";
    {
        // The buffer declares three float positions (36 bytes); the file holds one.
        const float onePosition[3] = {1.0f, 0.0f, 0.0f};
        std::ofstream(root / "short_buffer.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(onePosition), sizeof(onePosition));
        std::ofstream(modelPath) << R"({"asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "short_buffer.bin"}]})";
    }

    std::vector<std::string> lines;
    bool loaded = false;
    {
        ModelAsset asset(GUID::Generate(), modelPath);
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        loaded = asset.Load();
        Logger::Log::Flush();
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_FALSE(loaded);
    const std::string refusal = TestLog::FirstLineContaining(lines, "short_buffer.gltf");
    EXPECT_NE(refusal.find("data_too_short"), std::string::npos) << refusal;
}

TEST(GltfImport, ByteStrideOutsideTheGltfRangeIsRefused)
{
    for (const std::string_view stride : {"2", "18", "256", "9223372036854775807"})
    {
        const ModelLoad load = LoadModel(TriangleWithPositionStride(stride), "strided_triangle.gltf");
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded) << "byteStride " << stride;
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "strided_triangle.gltf");
        EXPECT_NE(refusal.find("byteStride " + std::string(stride)), std::string::npos) << refusal;
    }

    const ModelLoad load = LoadModel(kMorphViewWithAGibibyteStride, "morph_view_gibibyte_stride.gltf");
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "morph_view_gibibyte_stride.gltf");
    EXPECT_NE(refusal.find("byteStride 1073741824"), std::string::npos) << refusal;
}

TEST(GltfImport, BufferViewRunningPastItsBufferIsRefused)
{
    for (const size_t entries : {size_t{64}, size_t{16} * 1024u * 1024u})
    {
        const ModelLoad load = LoadModel(SparseViewsPastTheirBuffer(entries), "views_past_buffer.gltf");
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded);
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "views_past_buffer.gltf");
        const std::string expected = "buffer view 1 holds " + std::to_string(entries * 4u) +
                                     " bytes from byte 36, past the 52 bytes of buffer 0";
        EXPECT_NE(refusal.find(expected), std::string::npos) << refusal;
    }
}

TEST(GltfImport, AccessorWhoseExtentWrapsIsRefused)
{
    for (const std::string_view json : {kPositionCountWrappingItsExtent, kSparseCountWrappingItsExtent})
    {
        const ModelLoad load = LoadModel(json, "extent_wraps.gltf");
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded);
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "extent_wraps.gltf");
        EXPECT_NE(refusal.find("more bytes than a buffer can hold"), std::string::npos) << refusal;
    }
}

TEST(GltfImport, SkinWithFewerInverseBindMatricesThanJointsIsRefused)
{
    const ModelLoad load = LoadModel(kSkinShortOfInverseBindMatrices, "short_inverse_binds.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "short_inverse_binds.gltf");
    EXPECT_NE(refusal.find("inverseBindMatrices"), std::string::npos) << refusal;
}

TEST(GltfImport, NodeMatrixWithAProjectiveRowIsRefusedByName)
{
    const ModelLoad load = LoadModel(kProjectiveNodeMatrix, "projective_node.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "projective_node.gltf");
    EXPECT_NE(refusal.find("'Lens'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("not (0, 0, 0, 1)"), std::string::npos) << refusal;
}

TEST(GltfImport, RequiredExtensionsTheEngineLacksAreRefusedByName)
{
    const ModelLoad load = LoadModel(kRequiresUnimplementedExtensions, "requires_meshopt.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "requires_meshopt.gltf");
    EXPECT_NE(refusal.find("EXT_meshopt_compression"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("KHR_draco_mesh_compression"), std::string::npos) << refusal;
    EXPECT_EQ(refusal.find("KHR_mesh_quantization"), std::string::npos) << refusal;
}

TEST(GltfImport, RequiredMeshQuantizationLoads)
{
    ModelAsset asset(GUID::Generate(), "quantized.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kRequiresMeshQuantization), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    const Mesh& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    // Default import mirrors X.
    EXPECT_FLOAT_EQ(mesh.Vertices[0].Position[0], -1.0f);
    EXPECT_FLOAT_EQ(mesh.Vertices[1].Position[1], 1.0f);
    EXPECT_FLOAT_EQ(mesh.Vertices[2].Position[2], 1.0f);
}

// A load that succeeds leaves no reason from the asset's load before it.
TEST(GltfImport, ALoadThatSucceedsClearsTheReasonOfTheLoadBefore)
{
    ModelAsset asset(GUID::Generate(), "reloaded.gltf");
    ASSERT_FALSE(asset.LoadFromData(Bytes(kRequiresUnimplementedExtensions)));
    ASSERT_FALSE(asset.GetLoadFailure().empty());
    ASSERT_TRUE(asset.LoadFromData(Bytes(kRequiresMeshQuantization)));
    EXPECT_EQ(asset.GetLoadFailure(), "");
}

TEST(GltfImport, OptionalExtensionsTheEngineIgnoresAreListedOnce)
{
    ModelAsset asset(GUID::Generate(), "optional_extensions.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("GltfImportTests sink is live");
        loaded = ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kUsesOptionalExtensions), FbxLoaderOptions{});
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_TRUE(loaded);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "KHR_materials_dispersion"), 1u);
    const std::string listed = TestLog::FirstLineContaining(lines, "KHR_materials_dispersion");
    EXPECT_NE(listed.find("optional_extensions.gltf"), std::string::npos) << listed;
    EXPECT_EQ(listed.find("MSFT_lod"), std::string::npos) << listed;
    EXPECT_EQ(listed.find("KHR_materials_sheen"), std::string::npos) << listed;
}

TEST(GltfImport, SkeletonCountsTheJointClosureNotEveryNode)
{
    ModelAsset asset(GUID::Generate(), "decorated_skin.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kSkinWithDecorationNodes), FbxLoaderOptions{}));
    const auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(asset.GetSkeletonId());
    ASSERT_NE(skeleton, nullptr);
    EXPECT_EQ(skeleton->BoneCount, 8u);
    // Armature, Hip, Spine, Head: the joints and their one ancestor that is not a joint, a level each.
    EXPECT_EQ(skeleton->JointClosure, (std::vector<uint32>{1, 2, 3, 4}));
    EXPECT_EQ(skeleton->JointClosureLevelOffsets, (std::vector<uint32>{0, 1, 2, 3, 4}));
}

// The second node of a name and an unnamed node get keys of their own, and the import says once how sockets
// select them.
TEST(GltfImport, DuplicateAndUnnamedNodesGetDerivedKeys)
{
    ModelAsset asset(GUID::Generate(), "Mill.gltf");
    std::vector<std::string> lines;
    std::vector<std::string> keys;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        keys = ImportNodeSkeleton(asset, TriangleOnNamedNodes({"Blade", "Blade", ""})).BoneKeys;
        Logger::Log::Flush();
    }
    EXPECT_EQ(keys, (std::vector<std::string>{"Blade", "Blade#2", "Node#2"}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Model 'Mill': 2 nodes have no unique name. Sockets select them "
                                                   "as 'Blade#2', 'Node#2'. A key of this kind can change when a new "
                                                   "export adds, removes, renames or reorders nodes"),
              1u);
}

// An authored name that no other node has keeps its own text, so a derived key steps past it.
TEST(GltfImport, AnAuthoredUniqueNameKeepsItsKeyAgainstADerivedKey)
{
    ModelAsset asset(GUID::Generate(), "mill.gltf");
    const Animation::SkeletonData& skeleton =
        ImportNodeSkeleton(asset, TriangleOnNamedNodes({"Blade", "Blade", "Blade#2"}));
    EXPECT_EQ(skeleton.BoneKeys, (std::vector<std::string>{"Blade", "Blade#2@1", "Blade#2"}));
    EXPECT_EQ(skeleton.FindBoneByKey("Blade#2"), 2u);
    EXPECT_EQ(skeleton.FindBoneByKey("blade"), UINT32_MAX) << "keys are case-sensitive";
}

// A name longer than a socket holds gets a key that fits, and every key of a file is the same on two imports.
TEST(GltfImport, ALongNodeNameGetsAKeyThatFitsTheSocket)
{
    const std::string longName = "Blade_" + std::string(84, 'x');
    ASSERT_EQ(longName.size(), 90u);
    const std::string json = TriangleOnNamedNodes({longName, "Hub", "Hub", ""});
    ModelAsset first(GUID::Generate(), "mill.gltf");
    ModelAsset second(GUID::Generate(), "mill.gltf");
    const Animation::SkeletonData& firstSkeleton = ImportNodeSkeleton(first, json);
    const std::vector<std::string> firstKeys = firstSkeleton.BoneKeys;
    ASSERT_EQ(firstKeys.size(), 4u);
    EXPECT_EQ(firstSkeleton.FindBoneByKey(firstKeys[0]), 0u);
    EXPECT_EQ(firstKeys[0].size(), Animation::SkeletonData::kMaxBoneKeyBytes);
    EXPECT_EQ(firstKeys[0].substr(0, 55), longName.substr(0, 54) + "~");
    EXPECT_EQ(ImportNodeSkeleton(second, json).BoneKeys, firstKeys);
}

// A long name of characters of two bytes is cut between two characters.
TEST(GltfImport, ALongMultiByteNodeNameGetsAKeyCutBetweenCharacters)
{
    std::string name = "a";
    for (int character = 0; character < 40; ++character)
        name += "\xC3\xA9";
    ModelAsset asset(GUID::Generate(), "accents.gltf");
    const std::string key = ImportNodeSkeleton(asset, TriangleOnNamedNodes({name})).BoneKeys.at(0);
    EXPECT_LE(key.size(), Animation::SkeletonData::kMaxBoneKeyBytes);
    EXPECT_TRUE(IsValidUtf8(key)) << key;
    EXPECT_EQ(key.substr(0, 54), name.substr(0, 53) + "~") << "byte 54 is inside a character";
}

// Keys leave the authored names alone, so a clip channel binds by the name that the file gives.
TEST(GltfImport, AuthoredBoneNamesStayForClipBinding)
{
    ModelAsset asset(GUID::Generate(), "mill.gltf");
    const Animation::SkeletonData& skeleton = ImportNodeSkeleton(asset, TriangleOnNamedNodes({"Blade", "Blade", ""}));
    EXPECT_EQ(skeleton.BoneNames, (std::vector<std::string>{"Blade", "Blade", ""}));
    EXPECT_EQ(skeleton.BoneNameLookup.size(), 1u);
    EXPECT_EQ(skeleton.ResolveBoneIndex(HashStringId("Blade"), UINT32_MAX), 0u);
}

// The loaders write a model's skeleton in place on a reload, and an adopted reload copies the staged skeleton into the
// live id: each sets a new write stamp of the live skeleton.
TEST(GltfImport, AReloadAndAnAdoptedReloadSetANewSkeletonWriteStamp)
{
    auto& store = Engine::Renderer::SkeletonStore::Instance();
    ModelAsset live(GUID::Generate(), "stamp_skin.gltf");
    ASSERT_TRUE(live.LoadFromData(Bytes(kSkinWithDecorationNodes)));
    const uint32 skeletonId = live.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);
    const uint64 loaded = store.GetSkeletonWriteStamp(skeletonId);

    live.Unload();
    ASSERT_TRUE(live.LoadFromData(Bytes(kSkinWithDecorationNodes)));
    ASSERT_EQ(live.GetSkeletonId(), skeletonId) << "a reload in place keeps the skeleton id";
    const uint64 reloaded = store.GetSkeletonWriteStamp(skeletonId);
    EXPECT_NE(reloaded, loaded);

    auto staged = std::make_shared<ModelAsset>(GUID::Generate(), std::filesystem::path("stamp_skin.gltf"));
    ASSERT_TRUE(staged->LoadFromData(Bytes(kSkinWithDecorationNodes)));
    ASSERT_TRUE(live.AdoptReload(*staged));
    ASSERT_EQ(live.GetSkeletonId(), skeletonId) << "the adoption copies into the live id";
    EXPECT_NE(store.GetSkeletonWriteStamp(skeletonId), reloaded);
}

TEST(GltfImport, AReloadThroughTheTestAccessSetsANewSkeletonWriteStamp)
{
    auto& store = Engine::Renderer::SkeletonStore::Instance();
    ModelAsset asset(GUID::Generate(), "stamp_skin_access.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kSkinWithDecorationNodes), FbxLoaderOptions{}));
    const uint32 skeletonId = asset.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);
    const uint64 loaded = store.GetSkeletonWriteStamp(skeletonId);

    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kSkinWithDecorationNodes), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetSkeletonId(), skeletonId) << "a reload in place keeps the skeleton id";
    EXPECT_NE(store.GetSkeletonWriteStamp(skeletonId), loaded);
}

TEST(GltfImport, MorphTargetsImportInFileOrderWithEmptyTargetsKept)
{
    const Mesh mesh = LoadOnlyMesh(kThreeSparseMorphTargets, "three_sparse_morph_targets.gltf");
    ASSERT_EQ(mesh.MorphTargets.size(), 3u);
    EXPECT_EQ(mesh.MorphTargets[0].Name, "Smile");
    EXPECT_EQ(mesh.MorphTargets[1].Name, "Blink");
    EXPECT_EQ(mesh.MorphTargets[2].Name, "Frown");
    EXPECT_EQ(mesh.MorphTargetDefaultWeights, (Vector<float>{0.25f, 0.5f, 0.75f}));

    // The default import mirrors X: a file delta (x, y, z) is (-x, y, z) in the engine.
    const MorphTarget& smile = mesh.MorphTargets[0];
    EXPECT_EQ(smile.VertexIndices, (Vector<uint32>{1u, 3u}));
    EXPECT_EQ(smile.PositionDeltas, (Vector<float>{0.0f, 0.5f, 0.0f, -0.25f, 0.0f, 0.0f}));
    EXPECT_TRUE(smile.NormalDeltas.empty());

    const MorphTarget& blink = mesh.MorphTargets[1];
    EXPECT_TRUE(blink.VertexIndices.empty());
    EXPECT_TRUE(blink.PositionDeltas.empty());

    const MorphTarget& frown = mesh.MorphTargets[2];
    EXPECT_EQ(frown.VertexIndices, (Vector<uint32>{0u, 2u}));
    EXPECT_EQ(frown.PositionDeltas, (Vector<float>{0.0f, 0.0f, 0.0f, 0.0f, -0.5f, 0.125f}));
    EXPECT_EQ(frown.NormalDeltas, (Vector<float>{0.0f, 0.0f, 0.0f, 0.0f, 0.25f, -0.25f}));
}

// kThreeSparseMorphTargets with its one node replaced by `nodes` (a JSON array of `nodeCount` scene roots).
std::string ThreeSparseMorphTargetsOnNodes(std::string_view nodes, size_t nodeCount)
{
    std::string json(kThreeSparseMorphTargets);
    constexpr std::string_view kOneNode = R"("scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],)";
    const size_t at = json.find(kOneNode);
    EXPECT_NE(at, std::string::npos);
    std::string roots;
    for (size_t node = 0; node < nodeCount; ++node)
        roots += (node == 0 ? "" : ", ") + std::to_string(node);
    json.replace(at, kOneNode.size(), std::format(R"("scenes": [{{"nodes": [{}]}}], "nodes": {},)", roots, nodes));
    return json;
}

// A node's weights are the default weights of the mesh as that node draws it, before the mesh's own (glTF 2.0,
// Meshes, Morph Targets).
TEST(GltfImport, TheWeightsOfTheNodeThatDrawsAMeshAreItsDefaults)
{
    const Mesh mesh = LoadOnlyMesh(ThreeSparseMorphTargetsOnNodes(R"([{"mesh": 0, "weights": [0, 1, 0]}])", 1u),
                                   "node_weights.gltf");
    EXPECT_EQ(mesh.MorphTargetDefaultWeights, (Vector<float>{0.0f, 1.0f, 0.0f}));
}

// The nodes that draw a mesh with its first node's default weights share the mesh; the nodes that draw it with
// other weights share a copy with those weights, stored after the file's own meshes.
TEST(GltfImport, NodesThatDrawAMeshWithOtherWeightsShareACopyWithThoseWeights)
{
    constexpr std::string_view kNodes = R"([{"name": "Plain", "mesh": 0},
        {"name": "Open", "mesh": 0, "weights": [1, 0, 0.5], "translation": [2, 0, 0]},
        {"name": "Same", "mesh": 0, "translation": [4, 0, 0]},
        {"name": "AlsoOpen", "mesh": 0, "weights": [1, 0, 0.5], "translation": [6, 0, 0]}])";
    ModelAsset asset(GUID::Generate(), "nodes_with_weights.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(ThreeSparseMorphTargetsOnNodes(kNodes, 4u)),
                                                  FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 2u);

    const Mesh& plain = asset.GetMesh(0);
    EXPECT_EQ(plain.SourceNodeIndex, 0);
    EXPECT_EQ(plain.MorphTargetDefaultWeights, (Vector<float>{0.25f, 0.5f, 0.75f}));
    ASSERT_EQ(plain.ExtraPlacements.size(), 1u);
    EXPECT_EQ(plain.ExtraPlacements[0].SourceNodeIndex, 2);

    // The default import mirrors X: the node "Open" sits at -2 on X, "AlsoOpen" at -6.
    const Mesh& open = asset.GetMesh(1);
    EXPECT_EQ(open.SourceNodeIndex, 1);
    EXPECT_EQ(open.SourceNodeName, "Open");
    EXPECT_FLOAT_EQ(open.SourceNodeTransform[12], -2.0f);
    EXPECT_EQ(open.MorphTargetDefaultWeights, (Vector<float>{1.0f, 0.0f, 0.5f}));
    ASSERT_EQ(open.ExtraPlacements.size(), 1u);
    EXPECT_EQ(open.ExtraPlacements[0].SourceNodeIndex, 3);
    EXPECT_FLOAT_EQ(open.ExtraPlacements[0].SourceNodeTransform[12], -6.0f);
    EXPECT_EQ(open.Vertices.size(), plain.Vertices.size());
    EXPECT_EQ(open.MorphTargets.size(), plain.MorphTargets.size());
}

TEST(GltfImport, MorphTargetTangentDeltasAreKept)
{
    const Mesh mesh = LoadOnlyMesh(kThreeSparseMorphTargets, "three_sparse_morph_targets.gltf");
    ASSERT_EQ(mesh.MorphTargets.size(), 3u);
    EXPECT_TRUE(mesh.MorphTargets[0].TangentDeltas.empty());
    EXPECT_EQ(mesh.MorphTargets[2].TangentDeltas, (Vector<float>{-0.125f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f}));
}

// A GLB of `meshCount` meshes, each a triangle at (0,0,0), (1,0,0), (0,1,0) with `targetCount` morph targets
// named "shape<i>": target `movedTarget` moves vertex 0 by (0, 0, 1), every other target moves nothing, and
// mesh.weights gives `movedTarget` the default `defaultWeight` and every other target 0. One node draws each mesh;
// with `nodeFields`, one node for each entry draws mesh 0 with the entry's further JSON fields instead.
std::string TrianglesWithMorphTargets(size_t meshCount, size_t targetCount, size_t movedTarget, float defaultWeight,
                                      const std::vector<std::string>& nodeFields = {})
{
    std::string targets;
    std::string weights;
    std::string names;
    for (size_t i = 0; i < targetCount; ++i)
    {
        const std::string separator = i == 0 ? "" : ", ";
        targets += separator + (i == movedTarget ? R"({"POSITION": 2})" : R"({"POSITION": 1})");
        // A weight that is not finite is written as a JSON number past a float's range.
        const std::string weight = std::isfinite(defaultWeight) ? std::to_string(defaultWeight) : "1e999";
        weights += separator + (i == movedTarget ? weight : std::string("0"));
        names += separator + "\"shape" + std::to_string(i) + "\"";
    }
    std::string nodes;
    std::string sceneNodes;
    std::string meshes;
    const size_t nodeCount = nodeFields.empty() ? meshCount : nodeFields.size();
    for (size_t n = 0; n < nodeCount; ++n)
    {
        const std::string separator = n == 0 ? "" : ", ";
        nodes += separator + R"({"mesh": )" + (nodeFields.empty() ? std::to_string(n) + "}" : "0" + nodeFields[n] + "}");
        sceneNodes += separator + std::to_string(n);
    }
    for (size_t m = 0; m < meshCount; ++m)
    {
        const std::string separator = m == 0 ? "" : ", ";
        meshes += separator + R"({"primitives": [{"attributes": {"POSITION": 0}, "targets": [)" + targets +
                  R"(]}], "weights": [)" + weights + R"(], "extras": {"targetNames": [)" + names + "]}}";
    }
    const std::string json =
        R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [)" + sceneNodes + R"(]}], "nodes": [)" +
        nodes + R"(], "meshes": [)" + meshes +
        R"(], "accessors": [)"
        R"({"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},)"
        R"({"componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 0]},)"
        R"({"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 1]}],)"
        R"("bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 36}],)"
        R"("buffers": [{"byteLength": 72}]})";
    std::string bin;
    for (const Mathematics::Vector3& value : {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                              Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 1.0f),
                                              Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 0.0f)})
        TestFiles::AppendVector3Bytes(bin, value);
    return TestFiles::BinaryGltf(json, std::move(bin));
}

struct MorphTriangleLoad
{
    Vector<Mesh> Meshes;
    std::vector<std::string> Lines;
    uint64 ParseOptionsHash = 0;
};

MorphTriangleLoad LoadMorphTriangles(size_t meshCount, size_t targetCount, size_t movedTarget, float defaultWeight,
                                     const std::vector<std::string>& nodeFields = {})
{
    MorphTriangleLoad result;
    ModelAsset asset(GUID::Generate(), "many_shapes.glb");
    {
        TestLog::ScopedEngineLogCapture capture(&result.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(
            asset, Bytes(TrianglesWithMorphTargets(meshCount, targetCount, movedTarget, defaultWeight, nodeFields)),
            FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    result.Meshes = asset.GetMeshes();
    result.ParseOptionsHash = ModelAssetFbxTestAccess::ParseOptionsHash(asset);
    return result;
}

size_t LinesNamingUndrivenTargets(const std::vector<std::string>& lines)
{
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find("more morph targets than") != std::string::npos;
    }));
}

uint64 UnsaltedGltfParseOptionsHash()
{
    return Hashing::Fnv1a64Value(HashFbxLoaderOptions(FbxLoaderOptions{}), kGltfImportGeometryVersion);
}

// A target past the 64 an entity drives shows its default weight through the base shape: the import looks as
// the morph system shows the same delta at default 1 on target 63, and the targets stay as they are.
TEST(GltfImport, ADefaultWeightPastTheDrivenTargetsIsInTheBaseShape)
{
    const MorphTriangleLoad past = LoadMorphTriangles(1u, 70u, 69u, 1.0f);
    const MorphTriangleLoad driven = LoadMorphTriangles(1u, 70u, 63u, 1.0f);
    ASSERT_EQ(past.Meshes.size(), 1u);
    ASSERT_EQ(driven.Meshes.size(), 1u);
    const Mesh& pastMesh = past.Meshes[0];
    ASSERT_EQ(pastMesh.MorphTargets.size(), 70u);
    EXPECT_EQ(pastMesh.MorphTargets[69].Name, "shape69");
    EXPECT_EQ(pastMesh.MorphTargets[69].PositionDeltas, (Vector<float>{0.0f, 0.0f, 1.0f}));
    EXPECT_FLOAT_EQ(pastMesh.Vertices[0].Position[2], 1.0f);
    EXPECT_FLOAT_EQ(pastMesh.Vertices[1].Position[2], 0.0f);
    EXPECT_EQ(pastMesh.MorphTargetDefaultWeights[69], 0.0f);

    const Mesh& drivenMesh = driven.Meshes[0];
    EXPECT_EQ(drivenMesh.MorphTargetDefaultWeights[63], 1.0f);
    EXPECT_FLOAT_EQ(drivenMesh.Vertices[0].Position[2], 0.0f);
    const Mesh shown = CreateMorphedMesh(drivenMesh, drivenMesh.MorphTargetDefaultWeights.data(), 64u);
    ASSERT_EQ(shown.Vertices.size(), pastMesh.Vertices.size());
    EXPECT_EQ(std::memcmp(shown.Vertices.data(), pastMesh.Vertices.data(), sizeof(Vertex) * shown.Vertices.size()), 0);
    for (int c = 0; c < 3; ++c)
    {
        EXPECT_EQ(shown.MinBounds[c], pastMesh.MinBounds[c]);
        EXPECT_EQ(shown.MaxBounds[c], pastMesh.MaxBounds[c]);
    }

    // A default below 0 moves the base the other way, and the driven targets keep their defaults.
    const MorphTriangleLoad below = LoadMorphTriangles(1u, 70u, 69u, -0.5f);
    ASSERT_EQ(below.Meshes.size(), 1u);
    EXPECT_FLOAT_EQ(below.Meshes[0].Vertices[0].Position[2], -0.5f);
    Mesh bothDefaults = drivenMesh;
    bothDefaults.MorphTargetDefaultWeights[69] = 0.5f;
    EXPECT_TRUE(BakeUndrivenMorphDefaults(bothDefaults, 64u));
    EXPECT_EQ(bothDefaults.MorphTargetDefaultWeights[63], 1.0f);

    ASSERT_EQ(LinesNamingUndrivenTargets(past.Lines), 1u);
    EXPECT_NE(past.ParseOptionsHash, UnsaltedGltfParseOptionsHash());
    EXPECT_EQ(driven.ParseOptionsHash, UnsaltedGltfParseOptionsHash());
}

// The further JSON fields of a node whose weights give target `target` of `targetCount` the default `weight` and
// every other target 0.
std::string NodeWeightsFields(size_t targetCount, size_t target, float weight)
{
    std::string weights;
    for (size_t i = 0; i < targetCount; ++i)
        weights += (i == 0 ? "" : ", ") + (i == target ? std::to_string(weight) : std::string("0"));
    return R"(, "weights": [)" + weights + "]";
}

// A node that gives a target past the driven ones another default than its mesh bakes another base shape, so its
// cooked key is not the key of the mesh's own defaults. A node with the mesh's defaults keeps that key.
TEST(GltfImport, ANodeDefaultPastTheDrivenTargetsHasItsOwnCookedKey)
{
    const MorphTriangleLoad meshDefaults = LoadMorphTriangles(1u, 70u, 69u, 1.0f);
    const MorphTriangleLoad nodeDefaults = LoadMorphTriangles(1u, 70u, 69u, 1.0f, {NodeWeightsFields(70u, 69u, 0.5f)});
    const MorphTriangleLoad sameDefaults = LoadMorphTriangles(1u, 70u, 69u, 1.0f, {NodeWeightsFields(70u, 69u, 1.0f)});
    ASSERT_EQ(nodeDefaults.Meshes.size(), 1u);
    EXPECT_FLOAT_EQ(nodeDefaults.Meshes[0].Vertices[0].Position[2], 0.5f);
    EXPECT_NE(nodeDefaults.ParseOptionsHash, meshDefaults.ParseOptionsHash);
    EXPECT_EQ(sameDefaults.ParseOptionsHash, meshDefaults.ParseOptionsHash);
}

// Two nodes that give a mesh other defaults past the driven targets draw two base shapes: the mesh and its copy
// each bake the defaults of their own nodes, from the shape the file gives.
TEST(GltfImport, NodesWithOtherDefaultsPastTheDrivenTargetsEachBakeTheirOwnBaseShape)
{
    const MorphTriangleLoad load = LoadMorphTriangles(1u, 70u, 69u, 1.0f, {"", NodeWeightsFields(70u, 69u, 0.5f)});
    ASSERT_EQ(load.Meshes.size(), 2u);
    EXPECT_FLOAT_EQ(load.Meshes[0].Vertices[0].Position[2], 1.0f);
    EXPECT_FLOAT_EQ(load.Meshes[1].Vertices[0].Position[2], 0.5f);
    EXPECT_EQ(load.Meshes[0].MorphTargetDefaultWeights[69], 0.0f);
    EXPECT_EQ(load.Meshes[1].MorphTargetDefaultWeights[69], 0.0f);
}

// A GLB whose mesh 0 is a triangle with one morph target, drawn by one node for each entry of `nodeFields` (the
// node's further JSON fields), and `staticCount` triangles without targets after it, each drawn by a node of its own.
std::string MorphTriangleBesideStaticTriangles(const std::vector<std::string>& nodeFields, size_t staticCount)
{
    std::string nodes;
    std::string sceneNodes;
    for (size_t n = 0; n < nodeFields.size() + staticCount; ++n)
    {
        const std::string separator = n == 0 ? "" : ", ";
        const size_t mesh = n < nodeFields.size() ? 0u : n - nodeFields.size() + 1u;
        nodes += separator + R"({"mesh": )" + std::to_string(mesh) + (n < nodeFields.size() ? nodeFields[n] : "") + "}";
        sceneNodes += separator + std::to_string(n);
    }
    std::string meshes = R"({"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]})";
    for (size_t m = 0; m < staticCount; ++m)
        meshes += R"(, {"primitives": [{"attributes": {"POSITION": 0}}]})";
    const std::string json =
        R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [)" + sceneNodes + R"(]}], "nodes": [)" +
        nodes + R"(], "meshes": [)" + meshes +
        R"(], "accessors": [)"
        R"({"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},)"
        R"({"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 1]}],)"
        R"("bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 36}],)"
        R"("buffers": [{"byteLength": 72}]})";
    std::string bin;
    for (const Mathematics::Vector3& value : {Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                              Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 1.0f),
                                              Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 0.0f)})
        TestFiles::AppendVector3Bytes(bin, value);
    return TestFiles::BinaryGltf(json, std::move(bin));
}

// The meshes that the import of MorphTriangleBesideStaticTriangles(`nodeFields`, 32) gives, in mesh number order.
Vector<Mesh> LoadMorphTriangleBesideStaticTriangles(const std::vector<std::string>& nodeFields)
{
    ModelAsset asset(GUID::Generate(), "copy_beside_merged.glb");
    EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(MorphTriangleBesideStaticTriangles(nodeFields, 32u)),
                                                  FbxLoaderOptions{}));
    Vector<Mesh> meshes;
    for (uint32 meshId = 0; meshId < asset.GetMeshCount(); ++meshId)
        meshes.push_back(asset.GetMesh(meshId));
    return meshes;
}

// A copy for a node with other default weights comes after the meshes of the merge of static primitives: every other
// mesh has the number it has in the same file without node weights, so a saved MeshRenderer.meshId names it still.
TEST(GltfImport, ACopyForOtherDefaultWeightsKeepsTheNumbersOfTheMergedMeshes)
{
    const Vector<Mesh> plain = LoadMorphTriangleBesideStaticTriangles({"", R"(, "translation": [2, 0, 0])"});
    const Vector<Mesh> withCopy =
        LoadMorphTriangleBesideStaticTriangles({"", R"(, "translation": [2, 0, 0], "weights": [1])"});
    ASSERT_EQ(plain.size(), 2u) << "the 32 static triangles did not merge into one mesh";
    ASSERT_EQ(withCopy.size(), plain.size() + 1u);
    for (size_t meshId = 0; meshId < plain.size(); ++meshId)
    {
        EXPECT_EQ(withCopy[meshId].Name, plain[meshId].Name) << "mesh " << meshId;
        EXPECT_EQ(withCopy[meshId].Vertices.size(), plain[meshId].Vertices.size()) << "mesh " << meshId;
        EXPECT_EQ(withCopy[meshId].SourceNodeIndex, plain[meshId].SourceNodeIndex) << "mesh " << meshId;
    }
    EXPECT_EQ(withCopy.back().SourceNodeIndex, 1);
    EXPECT_EQ(withCopy.back().MorphTargetDefaultWeights, (Vector<float>{1.0f}));
}

// A default weight that is not finite (1e999 in the file) imports as 0, for a driven target and for one past the
// limit alike: the base shape and the cooked key stay as they are, and one line names the mesh's first such target.
TEST(GltfImport, ADefaultWeightThatIsNotFiniteImportsAsZero)
{
    for (const size_t movedTarget : {size_t{63}, size_t{69}})
    {
        const MorphTriangleLoad load =
            LoadMorphTriangles(1u, 70u, movedTarget, std::numeric_limits<float>::infinity());
        ASSERT_EQ(load.Meshes.size(), 1u);
        const Mesh& mesh = load.Meshes[0];
        EXPECT_EQ(mesh.MorphTargetDefaultWeights[movedTarget], 0.0f) << "target " << movedTarget;
        EXPECT_FLOAT_EQ(mesh.Vertices[0].Position[2], 0.0f) << "target " << movedTarget;
        EXPECT_EQ(load.ParseOptionsHash, UnsaltedGltfParseOptionsHash()) << "target " << movedTarget;
        const std::string name = "'shape" + std::to_string(movedTarget) + "'";
        EXPECT_EQ(std::count_if(load.Lines.begin(), load.Lines.end(), [&name](const std::string& line) {
                      return line.find("not a finite number") != std::string::npos &&
                             line.find(name) != std::string::npos;
                  }),
                  1)
            << "target " << movedTarget;
    }
}

// A file whose targets past the limit have no default weight keeps its base shape and its cooked key, and its
// meshes past the limit are reported in one line for the file.
TEST(GltfImport, TargetsPastTheLimitWithNoDefaultWeightAreReportedOnceForTheFile)
{
    const MorphTriangleLoad load = LoadMorphTriangles(2u, 70u, 69u, 0.0f);
    ASSERT_EQ(load.Meshes.size(), 2u);
    for (const Mesh& mesh : load.Meshes)
    {
        EXPECT_EQ(mesh.MorphTargets.size(), 70u);
        EXPECT_FLOAT_EQ(mesh.Vertices[0].Position[2], 0.0f);
    }
    EXPECT_EQ(load.ParseOptionsHash, UnsaltedGltfParseOptionsHash());

    ASSERT_EQ(LinesNamingUndrivenTargets(load.Lines), 1u);
    const auto line = std::find_if(load.Lines.begin(), load.Lines.end(), [](const std::string& text) {
        return text.find("more morph targets than") != std::string::npos;
    });
    EXPECT_NE(line->find("many_shapes.glb"), std::string::npos) << *line;
    EXPECT_NE(line->find("2 meshes"), std::string::npos) << *line;
    EXPECT_NE(line->find("64"), std::string::npos) << *line;
    EXPECT_NE(line->find("70"), std::string::npos) << *line;
    EXPECT_NE(line->find("'shape64'"), std::string::npos) << *line;
}

// 64 targets are all driven: the default weight stays a weight, the base shape and the cooked key do not change,
// and nothing is reported.
TEST(GltfImport, SixtyFourTargetsKeepTheirDefaultWeightsAndAreNotReported)
{
    const MorphTriangleLoad load = LoadMorphTriangles(1u, 64u, 63u, 1.0f);
    ASSERT_EQ(load.Meshes.size(), 1u);
    EXPECT_EQ(load.Meshes[0].MorphTargetDefaultWeights[63], 1.0f);
    EXPECT_FLOAT_EQ(load.Meshes[0].Vertices[0].Position[2], 0.0f);
    EXPECT_EQ(load.ParseOptionsHash, UnsaltedGltfParseOptionsHash());
    EXPECT_EQ(LinesNamingUndrivenTargets(load.Lines), 0u);
}

TEST(GltfImport, MorphTargetWhoseDataDoesNotLoadIsRefused)
{
    const ModelLoad load = LoadModel(kMorphTargetInUnloadedBuffer, "morph_target_in_unloaded_buffer.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "morph_target_in_unloaded_buffer.gltf");
    EXPECT_NE(refusal.find("morph target 0 ('morph_0') of mesh 0 has a POSITION accessor whose data does not load"),
              std::string::npos)
        << refusal;
}

TEST(GltfImport, SparseMorphValuesAreReadTightlyPackedBesideAStridedView)
{
    const Mesh mesh = LoadOnlyMesh(kSparseMorphBesideAStridedView, "sparse_morph_beside_strided_view.gltf");
    ASSERT_EQ(mesh.MorphTargets.size(), 1u);
    EXPECT_EQ(mesh.MorphTargets[0].VertexIndices, (Vector<uint32>{0u, 2u}));
    EXPECT_EQ(mesh.MorphTargets[0].PositionDeltas, (Vector<float>{-1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f}));
}

TEST(GltfImport, MorphTargetAccessorThatIsNotVec3IsRefused)
{
    const ModelLoad load = LoadModel(kMorphTargetOfFourComponents, "morph_target_four_components.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "morph_target_four_components.gltf");
    EXPECT_NE(refusal.find("POSITION accessor of 4 components"), std::string::npos) << refusal;
}

// cgltf_validate refuses a file whose sparse index is at or past its accessor's count before the loader
// reads it, so the accessor is built here: count 3, one u32 sparse index 3 and one VEC3 value.
TEST(GltfImport, UnpackingASparseIndexAtTheAccessorCountIsRefused)
{
    unsigned char bytes[16] = {};
    const uint32 index = 3u;
    const float value[3] = {5.0f, 6.0f, 7.0f};
    std::memcpy(bytes, &index, sizeof(index));
    std::memcpy(bytes + sizeof(index), value, sizeof(value));

    cgltf_buffer buffer{};
    buffer.size = sizeof(bytes);
    buffer.data = bytes;
    cgltf_buffer_view indicesView{};
    indicesView.buffer = &buffer;
    indicesView.size = sizeof(index);
    cgltf_buffer_view valuesView{};
    valuesView.buffer = &buffer;
    valuesView.offset = sizeof(index);
    valuesView.size = sizeof(value);

    cgltf_accessor accessor{};
    accessor.component_type = cgltf_component_type_r_32f;
    accessor.type = cgltf_type_vec3;
    accessor.count = 3u;
    accessor.stride = sizeof(value);
    accessor.is_sparse = 1;
    accessor.sparse.count = 1u;
    accessor.sparse.indices_buffer_view = &indicesView;
    accessor.sparse.indices_component_type = cgltf_component_type_r_32u;
    accessor.sparse.values_buffer_view = &valuesView;

    Vector<float> out;
    GltfSparseScratch scratch;
    const std::string problem = UnpackAccessorFloats(accessor, out, scratch);
    EXPECT_NE(problem.find("sparse index 3 is at or past its count of 3"), std::string::npos) << problem;
}

TEST(GltfImport, SparsePositionOverABufferViewImportsTheAppliedValues)
{
    const Mesh mesh = LoadOnlyMesh(kSparsePositionOverABufferView, "sparse_position_over_view.gltf");
    // The default import mirrors X: the view's (1, 0, 0) is (-1, 0, 0), and the sparse value replaces
    // vertex 2's (0, 1, 0).
    EXPECT_EQ(VertexPositions(mesh), (Vector<float>{0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f}));
}

TEST(GltfImport, SparsePositionWithoutABufferViewImportsItsValuesOverZeros)
{
    const Mesh mesh = LoadOnlyMesh(kSparsePositionWithoutABufferView, "sparse_position_without_view.gltf");
    EXPECT_EQ(VertexPositions(mesh), (Vector<float>{0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f}));
}

TEST(GltfImport, SparseNormalAndTexcoordImportTheAppliedValues)
{
    const Mesh mesh = LoadOnlyMesh(kSparseNormalAndTexcoord, "sparse_normal_and_texcoord.gltf");
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    const Vertex* vertices = mesh.Vertices.data();
    EXPECT_EQ(Vector<float>(vertices[0].Normal, vertices[0].Normal + 3), (Vector<float>{0.0f, 0.0f, 1.0f}));
    EXPECT_EQ(Vector<float>(vertices[1].Normal, vertices[1].Normal + 3), (Vector<float>{0.0f, 1.0f, 0.0f}));
    EXPECT_EQ(Vector<float>(vertices[1].TexCoords, vertices[1].TexCoords + 2), (Vector<float>{0.0f, 0.0f}));
    EXPECT_EQ(Vector<float>(vertices[2].TexCoords, vertices[2].TexCoords + 2), (Vector<float>{0.5f, 0.25f}));
}

// A triangle with normals and UVs and no TANGENT, under a material that is `materialJson`. U runs
// along +X in the file, V along +Y, the normal is +Z.
std::string TriangleWithoutTangents(std::string_view materialJson)
{
    return std::string(R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "material": 0}]}],
  "materials": [)") + std::string(materialJson) + R"(],
  "images": [{"uri": "data:image/png;base64,AA=="}],
  "textures": [{"source": 0}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 0, "byteOffset": 36, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 0, "byteOffset": 72, "componentType": 5126, "count": 3, "type": "VEC2"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}],
  "buffers": [{"byteLength": 96, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"}]
})";
}

TEST(GltfImport, ANormalMappedPrimitiveWithoutTangentsGetsAGeneratedFrame)
{
    const Mesh mesh =
        LoadOnlyMesh(TriangleWithoutTangents(R"({"normalTexture": {"index": 0}})"), "normal_mapped.gltf");
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    for (const Vertex& vertex : mesh.Vertices)
    {
        // The frame follows +U, which the default Mirror X conversion turns into -X.
        EXPECT_NEAR(vertex.Tangent[0], -1.0f, 1e-5f);
        EXPECT_NEAR(vertex.Tangent[1], 0.0f, 1e-5f);
        EXPECT_NEAR(vertex.Tangent[2], 0.0f, 1e-5f);
        EXPECT_EQ(vertex.Tangent[3], 1.0f) << "the handedness an authored glTF tangent of this primitive carries";
    }
}

// A cooked LOD cache stores whole vertices, so what the glTF loader produces is part of its key: the
// glTF parse-options hash carries kGltfImportGeometryVersion beside the options, and differs from
// the hash of the same options alone. Without it a project's LODs cooked before an import change
// keep the old vertices (zero tangents beside a LOD0 that has them).
TEST(GltfImport, TheLodCacheKeyCarriesTheGltfImportVersion)
{
    const FbxLoaderOptions options{};
    ModelAsset asset(GUID::Generate(), "plain.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(TriangleWithoutTangents(R"({"name": "Plain"})")),
                                                  options));
    EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(asset),
              Hashing::Fnv1a64Value(HashFbxLoaderOptions(options), kGltfImportGeometryVersion));
    EXPECT_NE(ModelAssetFbxTestAccess::ParseOptionsHash(asset), HashFbxLoaderOptions(options));
}

// The tangents the importer generates against the tangents an artist's tool wrote for the same
// mesh: one primitive of the Khronos Lantern with its authored TANGENT stream, imported as it is
// and again with the stream removed from the file. The generated frame must point the way the
// authored one does and keep its handedness, or the normal map's green channel reads inverted.
TEST(GltfImport, GeneratedTangentsAgreeWithTheAuthoredTangentsOfTheSameMesh)
{
    const std::filesystem::path fixture =
        GameEngine::TestPaths::StagedRoot() / "Engine/Tests/Fixtures/lantern_body_tangents.gltf";
    std::ifstream input(fixture, std::ios::binary);
    ASSERT_TRUE(input.is_open()) << fixture;
    const std::string authoredJson((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    constexpr std::string_view kTangentAttribute = R"(,"TANGENT":3)";
    ASSERT_NE(authoredJson.find(kTangentAttribute), std::string::npos) << "the fixture's TANGENT attribute";
    const std::string strippedJson = ReplacePlaceholder(authoredJson, kTangentAttribute, "");

    const Mesh authored = LoadOnlyMesh(authoredJson, "lantern_authored.gltf");
    const Mesh generated = LoadOnlyMesh(strippedJson, "lantern_generated.gltf");
    ASSERT_EQ(generated.Vertices.size(), authored.Vertices.size());
    ASSERT_GT(authored.Vertices.size(), 0u);

    size_t handednessAgrees = 0;
    double directionDotSum = 0.0;
    for (size_t i = 0; i < authored.Vertices.size(); ++i)
    {
        const float* a = authored.Vertices[i].Tangent;
        const float* g = generated.Vertices[i].Tangent;
        handednessAgrees += (a[3] > 0.0f) == (g[3] > 0.0f) ? 1u : 0u;
        const double aLength = std::sqrt(double(a[0]) * a[0] + double(a[1]) * a[1] + double(a[2]) * a[2]);
        directionDotSum += (double(a[0]) * g[0] + double(a[1]) * g[1] + double(a[2]) * g[2]) / aLength;
    }
    const double count = static_cast<double>(authored.Vertices.size());
    EXPECT_GT(handednessAgrees / count, 0.99)
        << handednessAgrees << " of " << authored.Vertices.size() << " vertices keep the authored handedness";
    EXPECT_GT(directionDotSum / count, 0.95) << "mean cosine between the generated and authored tangent";
}

// The clear coat normal map reads the same tangent frame as the base normal map.
TEST(GltfImport, ACoatNormalMappedPrimitiveWithoutTangentsGetsAGeneratedFrame)
{
    const Mesh mesh = LoadOnlyMesh(
        TriangleWithoutTangents(R"({"extensions": {"KHR_materials_clearcoat":
            {"clearcoatFactor": 1.0, "clearcoatNormalTexture": {"index": 0}}}})"),
        "coat_normal_mapped.gltf");
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    for (const Vertex& vertex : mesh.Vertices)
        EXPECT_NEAR(vertex.Tangent[0], -1.0f, 1e-5f);
}

// The anisotropy direction is measured from the tangent, so an anisotropic primitive needs a frame.
TEST(GltfImport, AnAnisotropicPrimitiveWithoutTangentsGetsAGeneratedFrame)
{
    const Mesh mesh = LoadOnlyMesh(
        TriangleWithoutTangents(R"({"extensions": {"KHR_materials_anisotropy": {"anisotropyStrength": 0.5}}})"),
        "anisotropic.gltf");
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    for (const Vertex& vertex : mesh.Vertices)
        EXPECT_NEAR(vertex.Tangent[0], -1.0f, 1e-5f);
}

// A GLB of the normal-mapped triangle of TriangleWithoutTangents with `targetCount` morph targets named
// "shape<i>": target 0 and target `movedTarget` move vertex 0 by (0, 0, 1), every other target moves nothing,
// and mesh.weights gives `movedTarget` the default `defaultWeight`. `pointsFirst` puts a points primitive with
// the same targets before the triangle.
std::string NormalMappedTriangleWithMorphTargets(size_t targetCount, size_t movedTarget, float defaultWeight,
                                                 bool pointsFirst = false)
{
    std::string targets;
    std::string weights;
    std::string names;
    for (size_t i = 0; i < targetCount; ++i)
    {
        const std::string separator = i == 0 ? "" : ", ";
        targets += separator + (i == 0 || i == movedTarget ? R"({"POSITION": 4})" : R"({"POSITION": 3})");
        weights += separator + (i == movedTarget ? std::to_string(defaultWeight) : std::string("0"));
        names += separator + "\"shape" + std::to_string(i) + "\"";
    }
    const std::string triangle =
        R"({"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "material": 0, "targets": [)" + targets + "]}";
    const std::string points = R"({"attributes": {"POSITION": 0}, "mode": 0, "targets": [)" + targets + "]}, ";
    const std::string json =
        R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],)"
        R"("meshes": [{"primitives": [)" + (pointsFirst ? points : std::string()) + triangle + R"(], "weights": [)" +
        weights + R"(], "extras": {"targetNames": [)" + names + "]}}],"
        R"("materials": [{"normalTexture": {"index": 0}}], "images": [{"uri": "data:image/png;base64,AA=="}],)"
        R"("textures": [{"source": 0}], "accessors": [)"
        R"({"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},)"
        R"({"bufferView": 0, "byteOffset": 36, "componentType": 5126, "count": 3, "type": "VEC3"},)"
        R"({"bufferView": 0, "byteOffset": 72, "componentType": 5126, "count": 3, "type": "VEC2"},)"
        R"({"componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 0]},)"
        R"({"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 1]}],)"
        R"("bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 36}],)"
        R"("buffers": [{"byteLength": 132}]})";
    std::string bin;
    auto appendFloat = [&bin](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        TestFiles::AppendUint32(bin, bits);
    };
    for (const float value : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,  // positions
                              0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,  // normals
                              0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,                    // UVs
                              0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}) // the moving target
        appendFloat(value);
    return TestFiles::BinaryGltf(json, std::move(bin));
}

// The morph system draws a weighted mesh through CreateMorphedMesh (MorphTargetSystem), which makes the tangent
// frame again from the moved positions. The frame keeps the handedness the mesh had: a glTF frame's (the
// generator's negated, as GeneratedTangentsAgreeWithTheAuthoredTangentsOfTheSameMesh needs) and a frame in the
// generator's own handedness (FBX's generated frames) alike. A flipped one reads the normal map's green inverted.
TEST(GltfImport, AMorphedMeshKeepsTheHandednessOfItsTangents)
{
    const Mesh loaded =
        LoadOnlyMesh(NormalMappedTriangleWithMorphTargets(70u, 69u, 0.0f), "normal_mapped_shapes.glb");
    ASSERT_EQ(loaded.MorphTargets.size(), 70u);
    Mesh generatorFrame = loaded;
    GenerateMeshTangents(generatorFrame, true);
    ASSERT_NE(generatorFrame.Vertices[0].Tangent[3], loaded.Vertices[0].Tangent[3]) << "the two conventions";

    for (const Mesh* source : {&loaded, static_cast<const Mesh*>(&generatorFrame)})
    {
        for (const float weight : {1.0f, 0.0f})
        {
            Vector<float> weights(source->MorphTargets.size(), 0.0f);
            weights[0] = weight;
            const Mesh morphed = CreateMorphedMesh(*source, weights.data(), weights.size());
            ASSERT_EQ(morphed.Vertices.size(), source->Vertices.size());
            EXPECT_EQ(morphed.Vertices[0].Position[2] != source->Vertices[0].Position[2], weight != 0.0f);
            for (size_t i = 0; i < source->Vertices.size(); ++i)
            {
                ASSERT_NE(source->Vertices[i].Tangent[3], 0.0f);
                EXPECT_EQ(morphed.Vertices[i].Tangent[3], source->Vertices[i].Tangent[3])
                    << "vertex " << i << " at weight " << weight
                    << (source == &loaded ? " of the glTF frame" : " of the generator's frame");
            }
        }
    }
}

// Two triangles, the second with mirrored UVs: its U runs the other way, so its frame has the other handedness.
// Each vertex of a morphed mesh keeps its own source handedness, in either convention.
TEST(GltfImport, EachVertexOfAMorphedMeshWithMirroredUVsKeepsItsOwnHandedness)
{
    Mesh generatorFrame;
    const float positions[6][2] = {{0, 0}, {1, 0}, {0, 1}, {2, 0}, {3, 0}, {2, 1}};
    const float uvs[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {0, 0}, {1, 1}};
    for (uint32 i = 0; i < 6u; ++i)
    {
        Vertex vertex;
        vertex.Position[0] = positions[i][0];
        vertex.Position[1] = positions[i][1];
        vertex.Normal[2] = 1.0f;
        vertex.TexCoords[0] = uvs[i][0];
        vertex.TexCoords[1] = uvs[i][1];
        generatorFrame.Vertices.push_back(vertex);
        generatorFrame.Indices.push_back(i);
    }
    GenerateMeshTangents(generatorFrame, true);
    ASSERT_EQ(generatorFrame.Vertices[0].Tangent[3], -generatorFrame.Vertices[3].Tangent[3]) << "the mirror";
    MorphTarget lift;
    lift.VertexIndices = {0u, 3u};
    lift.PositionDeltas = {0.0f, 0.0f, 0.25f, 0.0f, 0.0f, 0.25f};
    generatorFrame.MorphTargets.push_back(lift);
    Mesh gltfFrame = generatorFrame;
    for (Vertex& vertex : gltfFrame.Vertices)
        vertex.Tangent[3] = -vertex.Tangent[3];

    const float weight = 1.0f;
    for (const Mesh* source : {static_cast<const Mesh*>(&gltfFrame), static_cast<const Mesh*>(&generatorFrame)})
    {
        const Mesh morphed = CreateMorphedMesh(*source, &weight, 1u);
        ASSERT_NE(morphed.Vertices[0].Position[2], source->Vertices[0].Position[2]);
        for (size_t i = 0; i < source->Vertices.size(); ++i)
            EXPECT_EQ(morphed.Vertices[i].Tangent[3], source->Vertices[i].Tangent[3])
                << "vertex " << i << (source == &gltfFrame ? " of the glTF frame" : " of the generator's frame");
    }
}

TEST(GltfImport, APrimitiveWithoutANormalMapGetsNoTangents)
{
    const Mesh mesh = LoadOnlyMesh(TriangleWithoutTangents(R"({"name": "Plain"})"), "plain.gltf");
    ASSERT_EQ(mesh.Vertices.size(), 3u);
    // A zero tangent direction is what keeps the stream off the mesh (MeshGPURegistry).
    for (const Vertex& vertex : mesh.Vertices)
        EXPECT_EQ(Vector<float>(vertex.Tangent, vertex.Tangent + 3), (Vector<float>{0.0f, 0.0f, 0.0f}));
}

// A default weight past the driven targets goes into the base shape through CreateMorphedMesh, and the base
// keeps the handedness of the frame the import gave it: the same as with that default at 0.
TEST(GltfImport, ADefaultWeightInTheBaseShapeKeepsTheHandednessOfItsTangents)
{
    const Mesh baked = LoadOnlyMesh(NormalMappedTriangleWithMorphTargets(70u, 69u, 1.0f), "baked_shape.glb");
    const Mesh unbaked = LoadOnlyMesh(NormalMappedTriangleWithMorphTargets(70u, 69u, 0.0f), "unbaked_shape.glb");
    ASSERT_EQ(baked.Vertices.size(), unbaked.Vertices.size());
    ASSERT_NE(baked.Vertices[0].Position[2], unbaked.Vertices[0].Position[2]) << "the default weight moves vertex 0";
    for (size_t i = 0; i < baked.Vertices.size(); ++i)
    {
        ASSERT_NE(unbaked.Vertices[i].Tangent[3], 0.0f);
        EXPECT_EQ(baked.Vertices[i].Tangent[3], unbaked.Vertices[i].Tangent[3]) << "vertex " << i;
    }
}

// A glTF mesh whose first primitive the import skips (points, not triangles) is still counted and named in the
// file's line for targets past the limit.
TEST(GltfImport, AMeshWhoseFirstPrimitiveIsSkippedIsReportedForItsTargetsPastTheLimit)
{
    std::vector<std::string> lines;
    ModelAsset asset(GUID::Generate(), "points_first.glb");
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(
            asset, Bytes(NormalMappedTriangleWithMorphTargets(70u, 69u, 0.0f, true)), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    ASSERT_EQ(LinesNamingUndrivenTargets(lines), 1u);
    const auto line = std::find_if(lines.begin(), lines.end(), [](const std::string& text) {
        return text.find("more morph targets than") != std::string::npos;
    });
    EXPECT_NE(line->find("1 mesh holds"), std::string::npos) << *line;
    EXPECT_NE(line->find("'shape64'"), std::string::npos) << *line;
}

TEST(GltfImport, SparseJointsImportTheAppliedValues)
{
    const Mesh mesh = LoadOnlyMesh(kSparseJoints, "sparse_joints.gltf");
    EXPECT_EQ(mesh.Joints0, (Vector<uint16>{1, 0, 0, 0, 2, 3, 0, 0, 1, 0, 0, 0}));
}

TEST(GltfImport, SparseIndicesImportTheAppliedValues)
{
    const Mesh mesh = LoadOnlyMesh(kSparseIndices, "sparse_indices.gltf");
    // 0, 1, 2, 0, 2, 3 with each triangle's winding reversed by the default X mirror.
    EXPECT_EQ(mesh.Indices, (Vector<uint32>{0u, 2u, 1u, 0u, 3u, 2u}));
}

TEST(GltfImport, SparseIndexPastTheVertexCountIsRefused)
{
    const ModelLoad load = LoadModel(kSparseIndexPastTheVertices, "sparse_index_past_vertices.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "sparse_index_past_vertices.gltf");
    EXPECT_NE(refusal.find("primitive 0 of mesh 0 has an accessor for indices whose element 2 is vertex 3"),
              std::string::npos)
        << refusal;
}

TEST(GltfImport, BaseAttributeOfTheWrongTypeIsRefused)
{
    const ModelLoad load = LoadModel(kTexcoordOfThreeComponents, "texcoord_of_three_components.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "texcoord_of_three_components.gltf");
    EXPECT_NE(refusal.find("accessor for TEXCOORD_0 that is not VEC2"), std::string::npos) << refusal;
}

TEST(GltfImport, MaterialWithoutEmissionImportsNone)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"name": "Plain"})");
    ExpectEmissiveColor(material, 0.0f, 0.0f, 0.0f);
    EXPECT_TRUE(material.EmissiveTexture.empty());
}

TEST(GltfImport, EmissiveFactorImportsAsTheEmissiveColor)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"emissiveFactor": [0.25, 0.5, 1.0]})");
    ExpectEmissiveColor(material, 0.25f, 0.5f, 1.0f);
    EXPECT_TRUE(material.EmissiveTexture.empty());
}

TEST(GltfImport, EmissiveTextureImportsAsTheEmissiveMap)
{
    const ImportedMaterialData material =
        ImportOnlyMaterial(R"({"emissiveFactor": [1, 1, 1], "emissiveTexture": {"index": 0}})");
    EXPECT_EQ(material.EmissiveTexture, "__embedded:0");
    ExpectEmissiveColor(material, 1.0f, 1.0f, 1.0f);
}

TEST(GltfImport, EmissiveStrengthScalesTheEmissiveColor)
{
    const ImportedMaterialData material = ImportOnlyMaterial(
        R"({"emissiveFactor": [1.0, 0.5, 0.25],
            "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 4.0}}})");
    ExpectEmissiveColor(material, 4.0f, 2.0f, 1.0f);
}

// The specification's default factor is black, so a texture alone emits nothing.
TEST(GltfImport, EmissiveTextureUnderTheDefaultFactorImportsBlack)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"emissiveTexture": {"index": 0}})");
    EXPECT_EQ(material.EmissiveTexture, "__embedded:0");
    ExpectEmissiveColor(material, 0.0f, 0.0f, 0.0f);
}

// A 1x1 RGBA PNG, base64.
constexpr std::string_view kOnePixelPngBase64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGM4UaHxHwAF3AJoiJKY8QAAAABJRU5ErkJggg==";

// A triangle whose one material is `materialJson`, beside one image per URI in `imageUris` and one
// texture over each, in order.
std::string TriangleWithImageUris(std::string_view materialJson, const std::vector<std::string>& imageUris)
{
    std::string images;
    std::string textures;
    for (size_t index = 0; index < imageUris.size(); ++index) {
        images += (index ? ", " : "") + std::string(R"({"uri": ")") + imageUris[index] + R"("})";
        textures += (index ? ", " : "") + std::string(R"({"source": )") + std::to_string(index) + "}";
    }
    return std::string(R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]}],
  "materials": [)") + std::string(materialJson) + R"(],
  "images": [)" + images + R"(],
  "textures": [)" + textures + R"(],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";
}

// glTF-Embedded files carry their images as base64 data URIs. Every slot a material maps reads the
// decoded image bytes, and the MIME type comes from the URI, lower-cased and without parameters.
TEST(GltfImport, DataUriImagesImportTheirBytesForEverySlot)
{
    const std::string png(kOnePixelPngBase64);
    const std::string json = TriangleWithImageUris(
        R"({"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicRoughnessTexture": {"index": 1}},
            "normalTexture": {"index": 2}, "emissiveFactor": [1, 1, 1], "emissiveTexture": {"index": 3}})",
        {"data:image/png;base64," + png, "data:IMAGE/PNG;base64," + png, "data:image/png;name=normal;base64," + png,
         "data:image/png;base64," + png});
    ModelAsset asset(GUID::Generate(), "embedded.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMaterials().size(), 1u);
    const ImportedMaterialData& material = asset.GetMaterials()[0];
    const Vector<EmbeddedImage>& images = asset.GetEmbeddedImages();
    ASSERT_EQ(images.size(), 4u);

    const std::pair<const char*, const String*> slots[] = {{"base color", &material.DiffuseTexture},
                                                           {"metal-roughness", &material.SpecularTexture},
                                                           {"normal", &material.NormalTexture},
                                                           {"emissive", &material.EmissiveTexture}};
    for (size_t slot = 0; slot < std::size(slots); ++slot) {
        SCOPED_TRACE(slots[slot].first);
        EXPECT_EQ(*slots[slot].second, "__embedded:" + std::to_string(slot));
        const EmbeddedImage& image = images[slot];
        ASSERT_EQ(image.Data.Size(), 70u);
        EXPECT_EQ(std::memcmp(image.Data.Data(), "\x89PNG\r\n\x1a\n", 8), 0);
        EXPECT_EQ(image.Data.Data()[image.Data.Size() - 1], 0x82);
        EXPECT_EQ(image.MimeType, "image/png");
    }
}

// A data URI image that is not base64, or whose payload does not decode, imports empty, never as
// partly decoded bytes, with one warning per image that names the file, the image and the fix.
TEST(GltfImport, DataUriImagesThatDoNotDecodeImportEmptyWithAWarningEach)
{
    std::string badCharacter(kOnePixelPngBase64);
    badCharacter[badCharacter.size() / 2] = '!';
    const std::string json =
        TriangleWithImageUris("{}", {"data:image/png;base64," + badCharacter, "data:image/png,plain"});
    std::vector<std::string> lines;
    ModelAsset asset(GUID::Generate(), "undecodable.gltf");
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    const Vector<EmbeddedImage>& images = asset.GetEmbeddedImages();
    ASSERT_EQ(images.size(), 2u);
    for (size_t index = 0; index < images.size(); ++index) {
        SCOPED_TRACE(index);
        EXPECT_EQ(images[index].Data.Size(), 0u);
        const std::string named = "glTF 'undecodable.gltf': image " + std::to_string(index) + " has a data URI";
        const auto count = std::count_if(lines.begin(), lines.end(), [&](const std::string& line) {
            return line.find(named) != std::string::npos && line.find("re-export") != std::string::npos;
        });
        EXPECT_EQ(count, 1);
    }
}

// The occlusion map imports into each material's occlusion slot: a material with an occlusion map
// of its own names that image, and a file that packs occlusion, roughness and metalness into one
// image (ORM) names that image for both slots, since occlusion reads its R channel.
TEST(GltfImport, OcclusionTextureImportsAsTheOcclusionMap)
{
    const std::string png = "data:image/png;base64," + std::string(kOnePixelPngBase64);
    const std::string json = TriangleWithImageUris(
        R"({"name": "SeparateOcclusion", "occlusionTexture": {"index": 0}},
           {"name": "PackedOrm", "pbrMetallicRoughness": {"metallicRoughnessTexture": {"index": 1}},
            "occlusionTexture": {"index": 1, "strength": 1.0}})",
        {png, png});
    ModelAsset asset(GUID::Generate(), "occlusion.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMaterials().size(), 2u);
    const ImportedMaterialData& separate = asset.GetMaterials()[0];
    const ImportedMaterialData& packed = asset.GetMaterials()[1];
    EXPECT_EQ(separate.OcclusionTexture, "__embedded:0");
    EXPECT_TRUE(separate.SpecularTexture.empty());
    EXPECT_EQ(packed.OcclusionTexture, "__embedded:1");
    EXPECT_EQ(packed.SpecularTexture, "__embedded:1");
    ASSERT_EQ(asset.GetEmbeddedImages().size(), 2u);
    for (const EmbeddedImage& image : asset.GetEmbeddedImages())
        EXPECT_EQ(image.Data.Size(), 70u) << "the occlusion image's bytes did not survive the import";

    // The material each converts to samples the occlusion map in its aoMap slot.
    for (uint32_t index = 0; index < 2; ++index) {
        SCOPED_TRACE(index);
        const auto converted =
            Engine::Renderer::ModelMaterialBridge::Convert(asset.GetGUID(), index, asset.GetMaterials()[index]);
        const auto aoMap = converted.document.textures.find("aoMap");
        ASSERT_NE(aoMap, converted.document.textures.end());
        EXPECT_EQ(aoMap->second, "__embedded:" + std::to_string(index));
    }
}

// The surfaces have no occlusion strength input, so a strength other than 1 is reported once,
// naming the file, the material and the strength, and the map still imports.
TEST(GltfImport, OcclusionStrengthOtherThanOneIsReportedAsIgnored)
{
    const std::string json = TriangleWithImageUris(
        R"({"name": "HalfOcclusion", "occlusionTexture": {"index": 0, "strength": 0.5}})",
        {"data:image/png;base64," + std::string(kOnePixelPngBase64)});
    std::vector<std::string> lines;
    ModelAsset asset(GUID::Generate(), "occlusion_strength.gltf");
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(asset.GetMaterials().size(), 1u);
    EXPECT_EQ(asset.GetMaterials()[0].OcclusionTexture, "__embedded:0");
    const auto reported = std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find("glTF 'occlusion_strength.gltf': material 'HalfOcclusion' sets occlusion strength 0.5") !=
                   std::string::npos &&
               line.find("full strength") != std::string::npos;
    });
    EXPECT_EQ(reported, 1);
}

TEST(GltfImport, Color0RgbImportsWithOpaqueAlpha)
{
    const Mesh mesh = LoadOnlyMesh(kColor0RgbFloat, "color0_rgb_float.gltf");
    ASSERT_TRUE(mesh.HasColor0());
    EXPECT_EQ(mesh.Color0, (Vector<float>{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 0.0f, 1.0f, 0.0f, 0.0f, 0.25f, 1.0f}));
}

TEST(GltfImport, Color0NormalizedBytesImportAsZeroToOne)
{
    const Mesh mesh = LoadOnlyMesh(kColor0RgbaNormalizedBytes, "color0_rgba_bytes.gltf");
    ASSERT_TRUE(mesh.HasColor0());
    const Vector<float> expected{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 128.0f / 255.0f, 0.0f, 51.0f / 255.0f,
                                 0.0f, 0.0f, 1.0f, 0.0f};
    ASSERT_EQ(mesh.Color0.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        EXPECT_FLOAT_EQ(mesh.Color0[i], expected[i]) << "component " << i;
}

TEST(GltfImport, Color0OfTwoComponentsIsRefused)
{
    const ModelLoad load = LoadModel(kColor0OfTwoComponents, "color0_of_two_components.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "color0_of_two_components.gltf");
    EXPECT_NE(refusal.find("accessor for COLOR_0 that is not VEC3 or VEC4"), std::string::npos) << refusal;
}

TEST(GltfImport, ColorSetsPastColor0AreReportedOnce)
{
    ModelAsset asset(GUID::Generate(), "color1_on_two_primitives.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("GltfImportTests sink is live");
        loaded = ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kColor1OnTwoPrimitives), FbxLoaderOptions{});
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_TRUE(loaded);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "COLOR_1"), 1u);
    const std::string reported = TestLog::FirstLineContaining(lines, "COLOR_1");
    EXPECT_NE(reported.find("color1_on_two_primitives.gltf"), std::string::npos) << reported;
    EXPECT_NE(reported.find("only COLOR_0 is read"), std::string::npos) << reported;
    ASSERT_GE(asset.GetMeshCount(), 1u);
    const Mesh& mesh = asset.GetMesh(0);
    ASSERT_TRUE(mesh.HasColor0());
    // COLOR_0's colours, not COLOR_1's, on every vertex of both triangles.
    for (size_t v = 0; v < mesh.Color0.size() / 4; ++v) {
        const float* rgba = mesh.Color0.data() + v * 4;
        const size_t corner = v % 3;
        const float expected[3][4] = {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.5f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.25f, 1.0f}};
        EXPECT_EQ(Vector<float>(rgba, rgba + 4), Vector<float>(expected[corner], expected[corner] + 4)) << "vertex " << v;
    }
}

TEST(GltfImport, Color0BytesThatAreNotNormalizedAreRefused)
{
    const ModelLoad load = LoadModel(kColor0BytesNotNormalized, "color0_bytes_not_normalized.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "color0_bytes_not_normalized.gltf");
    EXPECT_NE(refusal.find("accessor for COLOR_0 that is not FLOAT, normalized UNSIGNED_BYTE or normalized UNSIGNED_SHORT"),
              std::string::npos)
        << refusal;
}

TEST(GltfImport, BaseAttributeWhoseDataDoesNotLoadIsRefused)
{
    const ModelLoad load = LoadModel(kNormalInUnloadedBuffer, "normal_in_unloaded_buffer.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "normal_in_unloaded_buffer.gltf");
    EXPECT_NE(refusal.find("accessor for NORMAL whose data does not load"), std::string::npos) << refusal;
}

TEST(GltfImport, SparseAccessorWithoutAViewOfAHugeCountIsRefused)
{
    struct Case
    {
        std::string_view Json;
        std::string_view Name;
        std::string_view Expected;
    };
    const Case cases[] = {
        {kSparseIndicesWithoutAViewOfAHugeCount, "huge_sparse_indices.gltf",
         "accessor 1 declares 1099511627776 elements without a buffer view, past the limit of 134217728"},
        {kSparsePositionWithoutAViewOfAHugeCount, "huge_sparse_position.gltf",
         "accessor 0 declares 1099511627776 elements without a buffer view, past the limit of 67108864"},
    };
    for (const Case& refused : cases)
    {
        const ModelLoad load = LoadModel(refused.Json, refused.Name);
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded) << refused.Name;
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, refused.Name);
        EXPECT_NE(refusal.find(refused.Expected), std::string::npos) << refusal;
    }
}

TEST(GltfImport, AccessorWithoutAViewPastItsCountLimitIsRefused)
{
    struct Case
    {
        std::string Json;
        std::string_view Expected;
    };
    const Case cases[] = {
        {AccessorsWithoutAView(134217729u, 1u),
         "accessor 1 declares 134217729 elements without a buffer view, past the limit of 134217728"},
        {AccessorsWithoutAView(3u, 67108865u),
         "accessor 2 declares 67108865 elements without a buffer view, past the limit of 67108864"},
        {std::string(kIndicesAlsoReadAsAnAttribute),
         "accessor 0 declares 67108865 elements without a buffer view, past the limit of 67108864"},
    };
    for (const Case& refused : cases)
    {
        const ModelLoad load = LoadModel(refused.Json, "accessors_without_view.gltf");
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded) << refused.Expected;
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "accessors_without_view.gltf");
        EXPECT_NE(refusal.find(refused.Expected), std::string::npos) << refusal;
    }
}

TEST(GltfImport, AccessorsWithoutAViewAtTheirCountLimitsLoad)
{
    // The index accessor holds no data, so the triangle imports unindexed.
    const Mesh mesh = LoadOnlyMesh(AccessorsWithoutAView(134217728u, 67108864u), "accessors_at_limit.gltf");
    EXPECT_EQ(mesh.Indices.size(), 3u);
}

// As UnpackingASparseIndexAtTheAccessorCountIsRefused, through the integer form: count 3 of u8 VEC4 (a
// JOINTS_0 accessor), one u32 sparse index 3 and one value.
TEST(GltfImport, UnpackingASparseIntegerIndexAtTheAccessorCountIsRefused)
{
    unsigned char bytes[8] = {};
    const uint32 index = 3u;
    const uint8 value[4] = {1u, 2u, 3u, 4u};
    std::memcpy(bytes, &index, sizeof(index));
    std::memcpy(bytes + sizeof(index), value, sizeof(value));

    cgltf_buffer buffer{};
    buffer.size = sizeof(bytes);
    buffer.data = bytes;
    cgltf_buffer_view indicesView{};
    indicesView.buffer = &buffer;
    indicesView.size = sizeof(index);
    cgltf_buffer_view valuesView{};
    valuesView.buffer = &buffer;
    valuesView.offset = sizeof(index);
    valuesView.size = sizeof(value);

    cgltf_accessor accessor{};
    accessor.component_type = cgltf_component_type_r_8u;
    accessor.type = cgltf_type_vec4;
    accessor.count = 3u;
    accessor.stride = sizeof(value);
    accessor.is_sparse = 1;
    accessor.sparse.count = 1u;
    accessor.sparse.indices_buffer_view = &indicesView;
    accessor.sparse.indices_component_type = cgltf_component_type_r_32u;
    accessor.sparse.values_buffer_view = &valuesView;

    Vector<uint32> out;
    GltfSparseScratch scratch;
    const std::string problem = UnpackAccessorIntegers(accessor, out, scratch);
    EXPECT_NE(problem.find("sparse index 3 is at or past its count of 3"), std::string::npos) << problem;
}

TEST(GltfImport, ExtrasOfEveryObjectKindReadBackByNameAsTheFileWritesThem)
{
    const ModelLoad load = LoadModel(ExtrasOnEveryObjectKind(), "extras_every_kind.gltf");
    ASSERT_TRUE(load.Loaded);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Scene, "Stage"), kSceneExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Node, "Body"), kNodeExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Mesh, "BodyMesh"), kMeshExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Material, "Skin"), kMaterialExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Animation, "Walk"), kAnimationExtras);
    EXPECT_TRUE(load.Extras.Find(ModelObjectKind::Mesh, "Body").empty()) << "a name reads only its own kind";
    EXPECT_TRUE(load.Extras.Find(ModelObjectKind::Node, "Plain").empty()) << "an object without extras reads empty";
    EXPECT_TRUE(load.Extras.Find(ModelObjectKind::Node, "Absent").empty());
}

TEST(GltfImport, MeshExtrasOfABinaryFileAreReadFromItsJsonChunk)
{
    const ModelLoad load = LoadModel(BinaryGltfWithMeshExtras(), "extras_binary.glb");
    ASSERT_TRUE(load.Loaded);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Mesh, "M"), kBinaryMeshExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Mesh, "M2"), kBinarySecondMeshExtras);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Node, "N"), kBinaryNodeExtras);
}

TEST(GltfImport, ExtrasOverTheObjectBoundAreNotKeptAndTheObjectIsNamed)
{
    const std::string atTheBound = ExtrasBlockOf(ModelExtras::kObjectBoundBytes);
    const ModelLoad load =
        LoadModel(NodesWithExtras({atTheBound, ExtrasBlockOf(ModelExtras::kObjectBoundBytes + 1u)}),
                  "extras_over_object_bound.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    ASSERT_TRUE(load.Loaded) << "the model loads without the refused block";
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Node, "Block1"), atTheBound);
    EXPECT_TRUE(load.Extras.Find(ModelObjectKind::Node, "Block2").empty());
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "extras_over_object_bound.gltf"), 1u);
    const std::string warning = TestLog::FirstLineContaining(load.Lines, "extras_over_object_bound.gltf");
    EXPECT_NE(warning.find("node 2 ('Block2') are not kept: they hold 262145 bytes"), std::string::npos) << warning;
    EXPECT_NE(warning.find("at most 262144 bytes"), std::string::npos) << warning;
}

TEST(GltfImport, ExtrasPastTheModelBoundKeepTheEarlierBlocksAndNameTheRest)
{
    // The bound charges each block with its object's name, "Block1" to "Block7" here: six bytes each.
    constexpr size_t kNameBytes = 6u;
    const std::string full = ExtrasBlockOf(ModelExtras::kObjectBoundBytes - kNameBytes);
    // Four full blocks and their names fill the model bound exactly; the fifth does not fit.
    const ModelLoad filled = LoadModel(NodesWithExtras({full, full, full, full, ExtrasBlockOf(10)}),
                                       "extras_fill_model_bound.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(filled.Lines, "sink is live"), 1u);
    ASSERT_TRUE(filled.Loaded);
    EXPECT_EQ(filled.Extras.Find(ModelObjectKind::Node, "Block4"), full);
    EXPECT_TRUE(filled.Extras.Find(ModelObjectKind::Node, "Block5").empty());
    ASSERT_EQ(TestLog::CountLinesContaining(filled.Lines, "extras_fill_model_bound.gltf"), 1u);
    const std::string filledWarning = TestLog::FirstLineContaining(filled.Lines, "extras_fill_model_bound.gltf");
    EXPECT_NE(filledWarning.find("node 5 ('Block5') (16 bytes with its name) are not kept: a model keeps at most "
                                 "1048576 bytes"),
              std::string::npos) << filledWarning;

    // 20 bytes short of the bound, a block that charges 30 does not fit; the blocks after it, charging 20 and 16,
    // would, and are not kept either.
    const std::string shortOfFull = ExtrasBlockOf(ModelExtras::kObjectBoundBytes - kNameBytes - 20u);
    const ModelLoad past = LoadModel(NodesWithExtras({full, full, full, shortOfFull, ExtrasBlockOf(30u - kNameBytes),
                                                      ExtrasBlockOf(20u - kNameBytes), ExtrasBlockOf(10)}),
                                     "extras_past_model_bound.gltf");
    ASSERT_TRUE(past.Loaded);
    EXPECT_EQ(past.Extras.Find(ModelObjectKind::Node, "Block1"), full);
    EXPECT_EQ(past.Extras.Find(ModelObjectKind::Node, "Block4"), shortOfFull);
    EXPECT_TRUE(past.Extras.Find(ModelObjectKind::Node, "Block5").empty());
    EXPECT_TRUE(past.Extras.Find(ModelObjectKind::Node, "Block6").empty());
    EXPECT_TRUE(past.Extras.Find(ModelObjectKind::Node, "Block7").empty());
    ASSERT_EQ(TestLog::CountLinesContaining(past.Lines, "extras_past_model_bound.gltf"), 1u);
    const std::string pastWarning = TestLog::FirstLineContaining(past.Lines, "extras_past_model_bound.gltf");
    EXPECT_NE(pastWarning.find("node 5 ('Block5') (30 bytes with its name) and of 2 later objects are not kept"),
              std::string::npos) << pastWarning;
}

TEST(GltfImport, ExtrasUnderANameTwoObjectsOfOneKindShareReadTheFirst)
{
    const ModelLoad load = LoadModel(kExtrasUnderSharedNames, "extras_shared_names.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    ASSERT_TRUE(load.Loaded);
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Node, "Socket"), R"({"first": 1})");
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Node, ""), R"({"unnamed": 1})") << "unnamed objects share the empty name";
    EXPECT_EQ(load.Extras.Find(ModelObjectKind::Mesh, "Socket"), R"({"mesh": 1})") << "names are per kind";
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "extras_shared_names.gltf"), 1u);
    const std::string warning = TestLog::FirstLineContaining(load.Lines, "extras_shared_names.gltf");
    EXPECT_NE(warning.find("node 1 ('Socket') and of 1 later object are not readable"), std::string::npos)
        << warning;
}

TEST(GltfImport, ReloadAdoptionReplacesTheExtrasAndUnloadClearsThem)
{
    ModelAsset live(GUID::Generate(), std::filesystem::path("extras_reload.gltf"));
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(live, Bytes(NodesWithExtras({R"({"v": 1})", R"({"gone": 1})"})),
                                                  FbxLoaderOptions{}));
    auto staged = std::make_shared<ModelAsset>(GUID::Generate(), std::filesystem::path("extras_reload.gltf"));
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(*staged, Bytes(NodesWithExtras({R"({"v": 2})"})), FbxLoaderOptions{}));
    ASSERT_EQ(live.GetExtras()->Find(ModelObjectKind::Node, "Block1"), R"({"v": 1})");

    ASSERT_TRUE(live.AdoptReload(*staged));
    EXPECT_EQ(live.GetExtras()->Find(ModelObjectKind::Node, "Block1"), R"({"v": 2})") << "the reload's text is read";
    EXPECT_TRUE(live.GetExtras()->Find(ModelObjectKind::Node, "Block2").empty()) << "a block the reload dropped is gone";
    EXPECT_EQ(staged->GetExtras()->Find(ModelObjectKind::Node, "Block1"), R"({"v": 1})") << "staged holds the old payload";

    staged.reset();
    live.Unload();
    EXPECT_TRUE(live.GetExtras()->Find(ModelObjectKind::Node, "Block1").empty()) << "Unload clears the table";
}

// A script reads a model's extras from any thread (ModelApi.GetExtras), so a reader races the reload's adoption and
// the unload on the main thread, and the initial load on the loader's thread. Each replaces the extras whole under the
// asset's mutex: a reader sees one table or another, never a torn one. Run under ASan to see a use after free.
TEST(GltfImport, GetExtrasRacesNoReloadSwap)
{
    constexpr int kSwaps = 10000;
    constexpr int kInitialLoads = 1000;
    const Vector<uint8> first = Bytes(NodesWithExtras({R"({"v": 1})"}));
    const Vector<uint8> second = Bytes(NodesWithExtras({R"({"v": 2})"}));
    std::atomic<bool> stop{false};
    std::atomic<int> torn{0};
    const auto readUntilStopped = [&](const ModelAsset& asset) {
        while (!stop.load(std::memory_order_relaxed))
        {
            const std::shared_ptr<const ModelExtras> extras = asset.GetExtras();
            const std::string_view text = extras->Find(ModelObjectKind::Node, "Block1");
            if (!text.empty() && text != R"({"v": 1})" && text != R"({"v": 2})")
                torn.fetch_add(1, std::memory_order_relaxed);
        }
    };

    ModelAsset live(GUID::Generate(), std::filesystem::path("extras_race.gltf"));
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(live, first, FbxLoaderOptions{}));
    std::thread reader(readUntilStopped, std::cref(live));
    for (int i = 0; i < kSwaps; ++i)
    {
        ModelAsset staged(GUID::Generate(), std::filesystem::path("extras_race.gltf"));
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(staged, (i % 2 == 0) ? second : first, FbxLoaderOptions{}));
        ASSERT_TRUE(live.AdoptReload(staged));
        if (i % 100 == 99)
            live.Unload();
    }
    stop.store(true);
    reader.join();

    for (int i = 0; i < kInitialLoads; ++i)
    {
        ModelAsset loading(GUID::Generate(), std::filesystem::path("extras_race_load.gltf"));
        stop.store(false);
        std::thread loadReader(readUntilStopped, std::cref(loading));
        std::thread loader([&] { EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(loading, first, FbxLoaderOptions{})); });
        loader.join();
        stop.store(true);
        loadReader.join();
    }
    EXPECT_EQ(torn.load(), 0);
}

TEST(GltfImport, AWeightsChannelMakesAMorphWeightChannelBesideTheTranslation)
{
    AnimationClip clip(GUID::Generate(), "blink.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        loaded = clip.LoadFromData(Bytes(kWeightsAndTranslationClip));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_TRUE(loaded);
    ASSERT_EQ(clip.GetChannels().size(), 2u);
    const AnimChannel& weight = clip.GetChannels()[0];
    EXPECT_EQ(weight.targetName, "morph_0");
    EXPECT_EQ(weight.path, AnimPath::MorphWeight);
    EXPECT_EQ(weight.boneIndex, 0u);
    const AnimChannel& translation = clip.GetChannels()[1];
    EXPECT_EQ(translation.targetName, "Mover");
    EXPECT_EQ(translation.path, AnimPath::Translation);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "skipped"), 0u);
}

namespace
{

// Writes a GLB of one animation that moves node "Mover" over `keyCount` keys to `path`. The animation's name has the
// five letters of "Swing", so the JSON chunk keeps the length that its header gives.
void WriteNamedClipGlb(const std::filesystem::path& path, size_t keyCount, std::string_view name)
{
    std::string glb = TestFiles::ClipGlb(keyCount, 10.0f, "{}");
    const size_t at = glb.find("\"Swing\"");
    ASSERT_NE(at, std::string::npos);
    ASSERT_EQ(name.size(), 5u);
    glb.replace(at + 1u, name.size(), name);
    std::ofstream(path, std::ios::binary).write(glb.data(), static_cast<std::streamsize>(glb.size()));
}

} // namespace

TEST(GltfImport, AClipLoadedAgainAfterAnUnloadReadsTheEditedFile)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-clip-edit-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path clipPath = root / "clip.glb";
    WriteNamedClipGlb(clipPath, 3u, "Swing");

    AnimationClip clip(GUID::Generate(), clipPath);
    ASSERT_TRUE(clip.Load());
    ASSERT_EQ(clip.GetChannels().size(), 1u);
    EXPECT_EQ(clip.GetChannels()[0].keys.size(), 3u);
    EXPECT_EQ(clip.EnumerateAnimationNames(), std::vector<std::string>{"Swing"});

    WriteNamedClipGlb(clipPath, 5u, "Lunge");
    clip.Unload();
    ASSERT_TRUE(clip.Load());
    ASSERT_EQ(clip.GetChannels().size(), 1u);
    EXPECT_EQ(clip.GetChannels()[0].keys.size(), 5u);
    EXPECT_EQ(clip.EnumerateAnimationNames(), std::vector<std::string>{"Lunge"});

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

TEST(GltfImport, AClipKeepsTheNamesOfItsFileAfterTheLoad)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("gltf-clip-names-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path clipPath = root / "clip.glb";
    WriteNamedClipGlb(clipPath, 3u, "Swing");

    AnimationClip clip(GUID::Generate(), clipPath);
    ASSERT_TRUE(clip.Load());
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);

    // The names come from the load's parse, not from a read when asked.
    EXPECT_EQ(clip.EnumerateAnimationNames(), std::vector<std::string>{"Swing"});
}

namespace
{

// One mesh of two primitives with two unnamed morph targets, drawn by the nodes A (1) and B (2). Animation 0, Step,
// keys the weights on B (0.25, 0.5 at 0 s; 0.75, 1 at 1 s) and then on A. Animation 1, CubicSpline, keys them on A
// with values 0.1, 0.2 at 0 s and 0.3, 0.4 at 1 s; the out-tangents at 0 s are 2, -1 and the in-tangents at 1 s
// are -3, 4 (the unused in-tangents at 0 s and out-tangents at 1 s are 9).
constexpr std::string_view kSharedMorphMeshClips = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1, 2]}],
  "nodes": [{"name": "Other"}, {"name": "A", "mesh": 0}, {"name": "B", "mesh": 0}],
  "meshes": [{"name": "Face", "primitives": [
    {"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}, {"POSITION": 1}]},
    {"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}, {"POSITION": 1}]}]}],
  "animations": [
    {"name": "Step", "samplers": [{"input": 2, "output": 3, "interpolation": "STEP"}],
     "channels": [{"sampler": 0, "target": {"node": 2, "path": "weights"}},
                  {"sampler": 0, "target": {"node": 1, "path": "weights"}}]},
    {"name": "Cubic", "samplers": [{"input": 2, "output": 4, "interpolation": "CUBICSPLINE"}],
     "channels": [{"sampler": 0, "target": {"node": 1, "path": "weights"}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 2, "type": "SCALAR", "min": [0], "max": [1]},
    {"bufferView": 3, "componentType": 5126, "count": 4, "type": "SCALAR"},
    {"bufferView": 4, "componentType": 5126, "count": 12, "type": "SCALAR"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 72, "byteLength": 8},
                  {"buffer": 0, "byteOffset": 80, "byteLength": 16},
                  {"buffer": 0, "byteOffset": 96, "byteLength": 48}],
  "buffers": [{"byteLength": 144, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAgD8AAIA+AAAAPwAAQD8AAIA/AAAQQQAAEEHNzMw9zcxMPgAAAEAAAIC/AABAwAAAgECamZk+zczMPgAAEEEAABBB"}]
})";

} // namespace

// Each target gets a channel named as the model names it and bound to the mesh's first node, which every primitive
// of the mesh carries; the second node's channel for the same targets is dropped with one line.
TEST(GltfImport, AWeightsChannelOnASharedMeshDrivesEachTargetOfEveryPrimitive)
{
    ModelAsset asset(GUID::Generate(), "shared_morph.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kSharedMorphMeshClips), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 2u);
    AnimationClip clip(GUID::Generate(), "shared_morph.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        loaded = clip.LoadFromData(Bytes(kSharedMorphMeshClips));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_TRUE(loaded);

    const std::vector<AnimChannel>& channels = clip.GetChannels();
    ASSERT_EQ(channels.size(), 2u);
    for (uint32 meshIndex = 0; meshIndex < asset.GetMeshCount(); ++meshIndex)
    {
        const Mesh& mesh = asset.GetMesh(meshIndex);
        ASSERT_EQ(mesh.MorphTargets.size(), 2u);
        EXPECT_EQ(mesh.SourceNodeIndex, 1);
        for (size_t target = 0; target < channels.size(); ++target)
        {
            EXPECT_EQ(channels[target].targetName, mesh.MorphTargets[target].Name);
            EXPECT_EQ(channels[target].boneIndex, 1u);
            EXPECT_EQ(channels[target].interp, AnimInterp::Step);
        }
    }
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[0], 0.5f), 0.25f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[1], 0.5f), 0.5f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[0], 1.5f), 0.75f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[1], 1.5f), 1.0f);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "from a second node"), 1u);
    const std::string dropped = TestLog::FirstLineContaining(lines, "from a second node");
    EXPECT_NE(dropped.find("mesh 'Face'"), std::string::npos) << dropped;
    EXPECT_NE(dropped.find("that channel is dropped"), std::string::npos) << dropped;
}

namespace
{

// glTF 2.0, Appendix C, cubic spline: p(t) = (2t^3 - 3t^2 + 1) v_k + t_d (t^3 - 2t^2 + t) b_k + (-2t^3 + 3t^2) v_k+1
// + t_d (t^3 - t^2) a_k+1. v are values, b out-tangents, a in-tangents, t_d the segment's seconds, t in [0, 1].
float GltfCubicSpline(float vk, float bk, float vk1, float ak1, float td, float t)
{
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * vk + td * (t3 - 2.0f * t2 + t) * bk + (-2.0f * t3 + 3.0f * t2) * vk1 +
           td * (t3 - t2) * ak1;
}

constexpr float kCubicTolerance = 1e-4f;

} // namespace

// Each target of a CubicSpline weights sampler plays its own value and tangents, which the output interleaves per key
// as in-tangents, values, out-tangents of all targets.
TEST(GltfImport, ACubicWeightsChannelPlaysEachTargetsOwnTangents)
{
    AnimationClip clip(GUID::Generate(), "shared_morph.gltf");
    clip.SetSelectedAnimationIndex(1u);
    ASSERT_TRUE(clip.LoadFromData(Bytes(kSharedMorphMeshClips)));
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    ASSERT_EQ(channels.size(), 2u);
    EXPECT_EQ(channels[0].interp, AnimInterp::CubicSpline);
    EXPECT_NEAR(Engine::Renderer::SampleMorphWeight(channels[0], 0.25f),
                GltfCubicSpline(0.1f, 2.0f, 0.3f, -3.0f, 1.0f, 0.25f), kCubicTolerance);
    EXPECT_NEAR(Engine::Renderer::SampleMorphWeight(channels[1], 0.25f),
                GltfCubicSpline(0.2f, -1.0f, 0.4f, 4.0f, 1.0f, 0.25f), kCubicTolerance);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[0], 1.0f), 0.3f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channels[1], 1.0f), 0.4f);
}

namespace
{

// Keys at 0, 2 and 3 s; per key an in-tangent, a value and an out-tangent, as a glTF CUBICSPLINE output stores them.
// The second rotation key has a negative w and a length of 1.5.
constexpr float kCurveTimes[3] = {0.0f, 2.0f, 3.0f};
constexpr float kCurveTranslation[3][3][3] = {{{0, 0, 0}, {0, 0, 0}, {3, -2, 1}},
                                              {{-1, 4, 2}, {1, 2, -1}, {2, 0, -3}},
                                              {{0, 1, 5}, {2, 1, 0}, {0, 0, 0}}};
constexpr float kCurveRotation[3][3][4] = {{{0, 0, 0, 0}, {0, 0, 0, 1}, {0.4f, 0.2f, -0.3f, 0}},
                                           {{0.3f, -0.5f, 0.2f, 0.1f}, {0, 0.9f, 0, -1.2f}, {-0.2f, 0.1f, 0.4f, 0.3f}},
                                           {{0.1f, 0.2f, 0.3f, -0.2f}, {0.6f, 0, 0, 0.8f}, {0, 0, 0, 0}}};
constexpr float kCurveScale[3][3][3] = {{{0, 0, 0}, {1, 1, 1}, {0.5f, -0.25f, 1}},
                                        {{1, 0.5f, -0.5f}, {2, 1.5f, 0.5f}, {-1, 0, 0.75f}},
                                        {{0.25f, 0.5f, 0}, {1, 2, 1}, {0, 0, 0}}};
constexpr float kCurveWeight[3][3][1] = {{{0}, {0}, {2}}, {{-1}, {1}, {0.5f}}, {{3}, {0.25f}, {0}}};

// Component `component` of `track` at `time`, between the first and the last key, by the glTF formula.
template <size_t N>
float GltfCurveAt(const float (&track)[3][3][N], size_t component, float time)
{
    const size_t key = time < kCurveTimes[1] ? 0u : 1u;
    const float td = kCurveTimes[key + 1] - kCurveTimes[key];
    return GltfCubicSpline(track[key][1][component], track[key][2][component], track[key + 1][1][component],
                           track[key + 1][0][component], td, (time - kCurveTimes[key]) / td);
}

template <typename T>
void AppendFloats(std::string& bin, const T& values)
{
    bin.append(reinterpret_cast<const char*>(&values), sizeof(values));
}

// Node "Mover" (0) has CUBICSPLINE translation, rotation and scale; node "Face" (1) draws a mesh of one morph target
// and has a CUBICSPLINE weights channel. Every track uses kCurveTimes.
std::string CubicCurvesGlb()
{
    constexpr float kPositions[3][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    constexpr float kTargetOffsets[3][3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    std::string bin;
    AppendFloats(bin, kPositions);        // byte 0, 36 bytes
    AppendFloats(bin, kTargetOffsets);    // byte 36, 36 bytes
    AppendFloats(bin, kCurveTimes);       // byte 72, 12 bytes
    AppendFloats(bin, kCurveTranslation); // byte 84, 108 bytes
    AppendFloats(bin, kCurveRotation);    // byte 192, 144 bytes
    AppendFloats(bin, kCurveScale);       // byte 336, 108 bytes
    AppendFloats(bin, kCurveWeight);      // byte 444, 36 bytes
    constexpr std::string_view kJson = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"name": "Mover"}, {"name": "Face", "mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "targets": [{"POSITION": 1}]}]}],
  "animations": [{"name": "Curves",
    "samplers": [{"input": 2, "output": 3, "interpolation": "CUBICSPLINE"},
                 {"input": 2, "output": 4, "interpolation": "CUBICSPLINE"},
                 {"input": 2, "output": 5, "interpolation": "CUBICSPLINE"},
                 {"input": 2, "output": 6, "interpolation": "CUBICSPLINE"}],
    "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}},
                 {"sampler": 1, "target": {"node": 0, "path": "rotation"}},
                 {"sampler": 2, "target": {"node": 0, "path": "scale"}},
                 {"sampler": 3, "target": {"node": 1, "path": "weights"}}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "SCALAR", "min": [0], "max": [3]},
    {"bufferView": 3, "componentType": 5126, "count": 9, "type": "VEC3"},
    {"bufferView": 4, "componentType": 5126, "count": 9, "type": "VEC4"},
    {"bufferView": 5, "componentType": 5126, "count": 9, "type": "VEC3"},
    {"bufferView": 6, "componentType": 5126, "count": 9, "type": "SCALAR"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 72, "byteLength": 12},
                  {"buffer": 0, "byteOffset": 84, "byteLength": 108},
                  {"buffer": 0, "byteOffset": 192, "byteLength": 144},
                  {"buffer": 0, "byteOffset": 336, "byteLength": 108},
                  {"buffer": 0, "byteOffset": 444, "byteLength": 36}],
  "buffers": [{"byteLength": 480}]
})";
    return TestFiles::BinaryGltf(std::string(kJson), bin);
}

} // namespace

// A CUBICSPLINE clip moves position, rotation, scale and weights along the glTF spline of its values and tangents,
// under the default Mirror X: engine x is -x, and a rotation keeps x and w and negates y and z.
TEST(GltfImport, ACubicClipPlaysTheGltfSplineOfItsValuesAndTangents)
{
    const std::string glb = CubicCurvesGlb();
    AnimationClip clip(GUID::Generate(), "curves.glb");
    ASSERT_TRUE(clip.LoadFromData(Bytes(glb)));
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    ASSERT_EQ(channels.size(), 4u);
    ASSERT_EQ(channels[3].path, AnimPath::MorphWeight);
    for (const AnimChannel& channel : channels)
        EXPECT_EQ(channel.interp, AnimInterp::CubicSpline);
    EXPECT_EQ(channels[1].keys[1].outTangentType[2], Animation::AnimTangentType::Custom) << "an Editor edit keeps the file's";

    Animation::SkeletonData rig;
    rig.BoneCount = 1;
    rig.Parent = {-1};
    rig.RestTranslation = {0.0f, 0.0f, 0.0f};
    rig.RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
    rig.RestScale = {1.0f, 1.0f, 1.0f};
    const std::vector<uint32> channelBones = {0u, 0u, 0u, UINT32_MAX};
    Engine::Renderer::PoseSampleWorkspace workspace;
    for (const float time : {0.5f, 1.0f, 1.5f, 2.25f, 2.75f})
    {
        Engine::Renderer::SampleLocalAnimationPose(rig, &clip, channelBones, time, workspace);
        const auto& pose = workspace.Pose[0];
        EXPECT_NEAR(pose.t.x, -GltfCurveAt(kCurveTranslation, 0, time), kCubicTolerance) << time;
        EXPECT_NEAR(pose.t.y, GltfCurveAt(kCurveTranslation, 1, time), kCubicTolerance) << time;
        EXPECT_NEAR(pose.t.z, GltfCurveAt(kCurveTranslation, 2, time), kCubicTolerance) << time;
        EXPECT_NEAR(pose.s.x, GltfCurveAt(kCurveScale, 0, time), kCubicTolerance) << time;
        EXPECT_NEAR(pose.s.y, GltfCurveAt(kCurveScale, 1, time), kCubicTolerance) << time;
        EXPECT_NEAR(pose.s.z, GltfCurveAt(kCurveScale, 2, time), kCubicTolerance) << time;
        float rotation[4] = {};
        float lengthSquared = 0.0f;
        for (size_t component = 0; component < 4; ++component)
        {
            rotation[component] = GltfCurveAt(kCurveRotation, component, time);
            lengthSquared += rotation[component] * rotation[component];
        }
        const float length = std::sqrt(lengthSquared);
        EXPECT_NEAR(pose.r.x, rotation[0] / length, kCubicTolerance) << time;
        EXPECT_NEAR(pose.r.y, -rotation[1] / length, kCubicTolerance) << time;
        EXPECT_NEAR(pose.r.z, -rotation[2] / length, kCubicTolerance) << time;
        EXPECT_NEAR(pose.r.w, rotation[3] / length, kCubicTolerance) << time;
        EXPECT_NEAR(Engine::Renderer::SampleMorphWeight(channels[3], time), GltfCurveAt(kCurveWeight, 0, time),
                    kCubicTolerance)
            << time;
    }
}

TEST(GltfImport, ChannelWithoutATargetNodeIsSkipped)
{
    AnimationClip clip(GUID::Generate(), "slide.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        loaded = clip.LoadFromData(Bytes(kNodelessChannelClip));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_TRUE(loaded);
    ASSERT_EQ(clip.GetChannels().size(), 1u);
    EXPECT_EQ(clip.GetChannels()[0].targetName, "Mover");
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "no target node"), 1u);
    const std::string skipped = TestLog::FirstLineContaining(lines, "no target node");
    EXPECT_NE(skipped.find("Slide"), std::string::npos) << skipped;
}

TEST(GltfImport, ClipAccessorWithoutAViewOfAHugeCountIsRefused)
{
    AnimationClip clip(GUID::Generate(), "huge_clip.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        loaded = clip.LoadFromData(Bytes(kClipOfAHugeKeyCountWithoutAView));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_FALSE(loaded);
    const std::string refusal = TestLog::FirstLineContaining(lines, "huge_clip.gltf");
    EXPECT_NE(refusal.find("accessor 0 declares 1099511627776 elements without a buffer view"), std::string::npos)
        << refusal;
}

// The budget is 64 times the bytes of a file's JSON and loaded buffers plus 256 MiB (268 435 456 bytes).
// Each case below is sized so that a loader without the budget, which sizes what is charged, stays
// under 1 GB of memory.
constexpr size_t kBudgetAllowance = size_t{256} * 1024 * 1024;

// Sixteen primitives share one POSITION of 2^19 elements without a buffer view: each sizes 2^19
// vertices and, unindexed, 2^19 indices, about 27 MB, and sixteen of them pass the budget of a file of
// under 2 KB.
TEST(GltfImport, PrimitivesSharingAPositionWithoutAViewPastTheBudgetAreRefused)
{
    const std::string json = PrimitivesSharingASparsePosition(16u, 524288u);
    ASSERT_LT(json.size(), 2048u);
    const ModelLoad load = LoadModel(json, "shared_sparse_position.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_sparse_position.gltf");
    const std::string expected =
        "of mesh 0 has an accessor for POSITION (accessor 0) whose 524288 elements are sized into " +
        std::to_string(sizeof(Vertex) + sizeof(uint32)) + " bytes each, more than the ";
    EXPECT_NE(refusal.find(expected), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("bytes left of the file's budget of "), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("16 primitives read this accessor"), std::string::npos) << refusal;
    // The tenth primitive: 10 x 524288 x 52 bytes, past the budget of a file of under 2 KB.
    EXPECT_NE(refusal.find("With this copy, the file is charged 272629760 bytes."), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("No import setting changes this budget."), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("reads its own accessor, or merge the primitives that share an accessor."),
              std::string::npos)
        << refusal;
}

// As above at the count limit of an accessor without a buffer view (2^26): the first primitive alone
// passes the budget, so the file is refused before any primitive's arrays are sized. Not in a run of a
// loader without the budget, which would size about 56 GB here.
TEST(GltfImport, PrimitivesSharingAPositionAtItsCountLimitAreRefusedAtTheFirstPrimitive)
{
    const std::string json = PrimitivesSharingASparsePosition(16u, 67108864u);
    const ModelLoad load = LoadModel(json, "shared_position_at_limit.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_position_at_limit.gltf");
    EXPECT_NE(refusal.find("primitive 0 of mesh 0 has an accessor for POSITION (accessor 0) whose 67108864 elements"),
              std::string::npos)
        << refusal;
}

// One primitive alone reads a POSITION of 2^26 elements without a buffer view: nothing shares the
// accessor, so the refusal states its fix in the declared count and gives no sharing advice.
TEST(GltfImport, OnePrimitivePastTheBudgetIsRefusedWithoutSharingAdvice)
{
    const ModelLoad load = LoadModel(PrimitivesSharingASparsePosition(1u, 67108864u), "unshared_position.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "unshared_position.gltf");
    EXPECT_NE(refusal.find("primitive 0 of mesh 0 has an accessor for POSITION (accessor 0) whose 67108864 elements"),
              std::string::npos)
        << refusal;
    EXPECT_NE(refusal.find("No import setting changes this budget. To load the file, re-export it so that this "
                           "accessor declares no more elements than the file holds data for."),
              std::string::npos)
        << refusal;
    EXPECT_EQ(refusal.find("read this accessor"), std::string::npos) << refusal;
    EXPECT_EQ(refusal.find("its own accessor"), std::string::npos) << refusal;
}

// Sixteen primitives share a POSITION of 2^18 elements without a buffer view, about 236 MB with the
// read scratch, which fits the budget of a file of about 2 KB. One channel then reads its own key times
// of 2^19 elements, about 67 MB: alone they fit the budget, but not the bytes the shared copies left.
// The refusal names those bytes and both fixes, not the count fix of an accessor past the whole budget.
TEST(GltfImport, UnsharedAccessorPastTheBytesEarlierChargesLeftIsRefusedWithBothFixes)
{
    std::string json = ReplacePlaceholder(
        PrimitivesSharingASparsePosition(16u, 262144u), R"("nodes": [{"mesh": 0}],)",
        R"("nodes": [{"mesh": 0}], "animations": [{"name": "Slide",
          "samplers": [{"input": 1, "output": 2, "interpolation": "LINEAR"}],
          "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}],)");
    json = ReplacePlaceholder(json, R"({"bufferView": 1}}
  }])",
                              R"({"bufferView": 1}}
  }, {"componentType": 5126, "count": 524288, "type": "SCALAR", "min": [0], "max": [0]},
     {"componentType": 5126, "count": 524288, "type": "VEC3"}])");
    const ModelLoad load = LoadModel(json, "unshared_keys_after_shared_position.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "unshared_keys_after_shared_position.gltf");
    EXPECT_NE(refusal.find("has a key time accessor (accessor 1) whose 524288 elements"), std::string::npos)
        << refusal;
    EXPECT_NE(refusal.find("Other arrays of the file already charge "), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("To load the file, re-export it so that each primitive, morph target and animation channel "
                           "reads its own accessor, and each accessor declares no more elements than the file holds "
                           "data for."),
              std::string::npos)
        << refusal;
    EXPECT_EQ(refusal.find("this accessor declares no more elements"), std::string::npos) << refusal;
}

// A buffer without a URI holds no data, so its declared byteLength does not raise the budget: the file
// of the first test with one more buffer of 9 * 10^18 bytes is refused as that file is.
TEST(GltfImport, BufferWithoutAUriDoesNotRaiseTheBudget)
{
    const std::string json =
        ReplacePlaceholder(PrimitivesSharingASparsePosition(16u, 524288u), R"(=="}])",
                           R"(=="}, {"byteLength": 9000000000000000000}])");
    const ModelLoad load = LoadModel(json, "unloaded_buffer.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "unloaded_buffer.gltf");
    EXPECT_NE(refusal.find("has an accessor for POSITION (accessor 0) whose 524288 elements"), std::string::npos)
        << refusal;
}

// A dense POSITION of 65536 vertices in a file of F = about 1.05 MB (its JSON, which holds the 0.79 MB
// buffer as a base64 data URI, counted once) costs 65536 x 52 bytes, 3 407 872, per unindexed
// primitive that reads it, plus 65536 x 68 bytes of read scratch once. 85 primitives charge
// 294 125 568 bytes: past 256 MiB + F (about 269.5 MB), within 256 MiB + 64 F (about 335.8 MB), so the
// multiple of the file's bytes admits them.
TEST(GltfImport, DenseAccessorSharedPastTheAllowanceLoadsWithinTheMultiple)
{
    const std::string json = PrimitivesSharingAZeroedPosition(85u);
    ASSERT_GT(json.size(), 1048576u);
    ASSERT_LT(json.size(), 1056768u);
    const ModelLoad load = LoadModel(json, "shared_dense_within.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_TRUE(load.Loaded);
    EXPECT_EQ(TestLog::CountLinesContaining(load.Lines, "is not loaded"), 0u);
}

// As above with 120 primitives: 413 401 088 bytes, past 256 MiB + 64 F (about 335.8 MB).
TEST(GltfImport, DenseAccessorSharedPastTheMultipleIsRefused)
{
    const std::string json = PrimitivesSharingAZeroedPosition(120u);
    ASSERT_LT(json.size(), 1056768u);
    const ModelLoad load = LoadModel(json, "shared_dense_past.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_dense_past.gltf");
    EXPECT_NE(refusal.find("has an accessor for POSITION (accessor 0) whose 65536 elements"), std::string::npos)
        << refusal;
}

// Twenty primitives of three vertices share one index accessor of 2^22 elements without a buffer view:
// 20 x 2^22 x 4 bytes, about 335 MB, of indices pass the budget of a file of about 2 KB.
TEST(GltfImport, IndicesSharedWithoutAViewPastTheBudgetAreRefused)
{
    const ModelLoad load = LoadModel(PrimitivesSharingSparseIndices(20u, 4194304u), "shared_indices.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_indices.gltf");
    EXPECT_NE(refusal.find("has an accessor for indices (accessor 1) whose 4194304 elements are sized into 4 bytes "
                           "each"),
              std::string::npos)
        << refusal;
}

// Four primitives share a POSITION and a WEIGHTS_0 of J = 1 266 000 elements without a buffer view.
// Each charges 16 J of weights, then 52 J of vertices: the budget, about 212.1 J, holds three primitives
// (204 J), and the weights of the fourth do not fit the 8.1 J left.
TEST(GltfImport, WeightsPastTheBudgetAreRefusedByName)
{
    const ModelLoad load = LoadModel(PrimitivesSharingASparseVec4("WEIGHTS_0", 4u, 1266000u), "shared_weights.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_weights.gltf");
    EXPECT_NE(refusal.find("primitive 3 of mesh 0 has an accessor for WEIGHTS_0 (accessor 1) whose 1266000 "
                           "elements are sized into 16 bytes each"),
              std::string::npos)
        << refusal;
}

// As above with COLOR_0, which LoadGLTF sizes as four floats per element of its own count.
TEST(GltfImport, VertexColorsPastTheBudgetAreRefusedByName)
{
    const ModelLoad load = LoadModel(PrimitivesSharingASparseVec4("COLOR_0", 4u, 1266000u), "shared_colors.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_colors.gltf");
    EXPECT_NE(refusal.find("primitive 3 of mesh 0 has an accessor for COLOR_0 (accessor 1) whose 1266000 "
                           "elements are sized into 16 bytes each"),
              std::string::npos)
        << refusal;
}

// Twenty morph targets of one primitive of 2^20 vertices share one POSITION delta accessor. The vertices
// charge 2^20 x 52 bytes, about 55 MB, and each target 2^20 x 16 bytes (a vertex index and a position
// delta), about 17 MB: twelve targets fit the budget of a file of about 1 KB, and the thirteenth does not.
TEST(GltfImport, MorphTargetsSharingAnAccessorPastTheBudgetAreRefused)
{
    const ModelLoad load = LoadModel(MorphTargetsSharingAnAccessor(20u, 1048576u), "shared_morph.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_morph.gltf");
    EXPECT_NE(refusal.find("has a POSITION accessor (accessor 1) whose 1048576 elements are sized into 16 bytes each"),
              std::string::npos)
        << refusal;
}

// Sixteen channels share one sampler of 2^18 keys without a buffer view: each sizes 2^18 keys of about
// 34 MB, and sixteen of them pass the budget of a standalone clip load.
TEST(GltfImport, ChannelsSharingASamplerWithoutAViewPastTheBudgetAreRefused)
{
    const ClipLoad load = LoadClip(AnimationsSharingASampler(1u, 16u, 262144u), "shared_sampler.gltf");
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_sampler.gltf");
    EXPECT_NE(refusal.find("the clip of animation 0 is not loaded"), std::string::npos) << refusal;
    const std::string expected =
        "of animation 0 ('Slide') has a key time accessor (accessor 0) whose 262144 elements are sized into " +
        std::to_string(sizeof(Animation::AnimKeyframe)) + " bytes each, more than the ";
    EXPECT_NE(refusal.find(expected), std::string::npos) << refusal;
}

// A model loads each animation as an embedded clip that stays resident. Four animations of 32 channels
// share a sampler of 2^15 keys: each clip, 32 x 2^15 x 128 bytes (134 MB), fits a budget of its own,
// but the four pass the one budget the model charges them to.
TEST(GltfImport, AnimationsOfAModelShareOneBudget)
{
    const ModelLoad load = LoadModel(AnimationsSharingASampler(4u, 32u, 32768u), "shared_animations.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "is not loaded");
    EXPECT_NE(refusal.find("shared_animations.gltf' is not loaded: channel "), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("('Slide') has a key time accessor (accessor 0) whose 32768 elements"), std::string::npos)
        << refusal;
}

// A folder of its own under the temporary directory, holding shared.bin (the 786 432 zero bytes of
// kPrimitivesSharingAZeroedPosition's buffer) and an empty folder sub; removed with all it holds when the
// test ends.
struct SharedBinFolder
{
    SharedBinFolder()
        : Root(std::filesystem::temp_directory_path() / ("gltf-import-" + GUID::Generate().ToString()))
    {
        std::filesystem::create_directories(Root / "sub");
        const std::string zeros(kZeroedPositionVertices * 12u, '\0');
        std::ofstream(Root / "shared.bin", std::ios::binary)
            .write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }

    ~SharedBinFolder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(Root, ignored);
    }

    std::filesystem::path Root;
};

// Loads shared_file.gltf in `folder`: 100 primitives share kPrimitivesSharingAZeroedPosition's POSITION,
// whose buffer is given once per URI in `uris`, each of 786 432 bytes. The primitives charge
// 100 x 65536 x 52 + 65536 x 68 = 345 243 648 bytes. A budget that counts shared.bin once, 256 MiB + 64 x
// about 0.79 MB (about 319.0 MB), refuses them; one that counts it twice (about 369.4 MB) admits them.
ModelLoad LoadPrimitivesNamingSharedBin(const SharedBinFolder& folder, const std::vector<std::string_view>& uris)
{
    std::string buffers;
    for (const std::string_view uri : uris)
    {
        buffers += std::string(buffers.empty() ? "" : ", ") + R"({"byteLength": 786432, "uri": ")" +
                   std::string(uri) + R"("})";
    }
    const std::string primitives = ReplacePlaceholder(kPrimitivesSharingAZeroedPosition, "PRIMITIVES",
                                                      Repeated(100u, R"({"attributes": {"POSITION": 0}})"));
    const std::string json = ReplacePlaceholder(
        primitives, R"({"byteLength": 786432, "uri": "data:application/octet-stream;base64,ZEROS"})", buffers);
    return LoadModel(json, folder.Root / "shared_file.gltf");
}

// Buffers name shared.bin three times as "shared.bin", and once each as "./shared.bin",
// "sub/../shared.bin", "shared%2Ebin" and "/shared.bin", which cgltf_load_buffers appends to the glTF
// file's folder as it does any URI. Where the file system folds case (NTFS, APFS by default), one more
// names it "SHARED.BIN", which only resolving the name on disk gives shared.bin's key; a case-sensitive
// file system has no such file, so the spelling is left out there. The file counts once, so the
// primitives are refused.
TEST(GltfImport, BuffersNamingOneFileCountItOnce)
{
    const SharedBinFolder folder;
    std::vector<std::string_view> uris = {"shared.bin",        "shared.bin",   "shared.bin", "./shared.bin",
                                          "sub/../shared.bin", "shared%2Ebin", "/shared.bin"};
    std::error_code error;
    const bool caseFolds = std::filesystem::equivalent(folder.Root / "SHARED.BIN", folder.Root / "shared.bin", error);
    if (caseFolds)
        uris.push_back("SHARED.BIN");
    RecordProperty("caseVariant", caseFolds ? std::string("SHARED.BIN added") : "left out: " + error.message());
    const ModelLoad load = LoadPrimitivesNamingSharedBin(folder, uris);
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_file.gltf");
    EXPECT_NE(refusal.find("has an accessor for POSITION (accessor 0) whose 65536 elements"), std::string::npos)
        << refusal;
}

// As above with "shared.bin" and "d0/shared.bin", a symbolic link to "../shared.bin": the link counts as
// the file it names, so the primitives are refused.
TEST(GltfImport, BufferNamingASymbolicLinkCountsTheLinkedFileOnce)
{
    const SharedBinFolder folder;
    std::filesystem::create_directories(folder.Root / "d0");
    std::error_code error;
    std::filesystem::create_symlink("../shared.bin", folder.Root / "d0" / "shared.bin", error);
    if (error)
        GTEST_SKIP() << "this process cannot create symbolic links (Windows needs Developer Mode or elevation): "
                     << error.message();
    const ModelLoad load = LoadPrimitivesNamingSharedBin(folder, {"shared.bin", "d0/shared.bin"});
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "shared_file.gltf");
    EXPECT_NE(refusal.find("has an accessor for POSITION (accessor 0) whose 65536 elements"), std::string::npos)
        << refusal;
}

// GltfAllocationBudget::Charge on a document of no bytes, whose budget is the allowance alone: a charge
// fits up to the last byte and not one past it; a charge whose product would pass a size_t is refused
// and charges nothing; zero bytes per element charge nothing; and file bytes that pass a size_t
// saturate the budget instead of wrapping to a small one.
TEST(GltfImport, AllocationBudgetChargesToItsLastByteAndNeverWraps)
{
    constexpr size_t kLargest = std::numeric_limits<size_t>::max();
    cgltf_accessor accessor{};
    cgltf_data document{};
    document.accessors = &accessor;
    document.accessors_count = 1;

    GltfAllocationBudget exact(document, {});
    EXPECT_TRUE(exact.Charge(accessor, kBudgetAllowance - 1u, 1u).empty());
    EXPECT_TRUE(exact.Charge(accessor, 1u, 1u).empty());
    const std::string pastTheLastByte = exact.Charge(accessor, 1u, 1u);
    EXPECT_NE(pastTheLastByte.find("(accessor 0) whose 1 elements are sized into 1 bytes each, more than the 0 bytes "
                                   "left of the file's budget of 268435456"),
              std::string::npos)
        << pastTheLastByte;

    GltfAllocationBudget wrapping(document, {});
    EXPECT_FALSE(wrapping.Charge(accessor, kLargest, 2u).empty());
    EXPECT_FALSE(wrapping.Charge(accessor, 2u, kLargest).empty());
    EXPECT_FALSE(wrapping.Charge(accessor, kLargest / 2u + 1u, 2u).empty());
    EXPECT_FALSE(wrapping.Charge(accessor, kLargest / 128u + 1u, 128u).empty());
    EXPECT_TRUE(wrapping.Charge(accessor, kLargest, 0u).empty());
    EXPECT_TRUE(wrapping.Charge(accessor, kBudgetAllowance, 1u).empty());

    uint8 byte = 0;
    cgltf_buffer buffers[2] = {};
    buffers[0].size = kLargest;
    buffers[0].data = &byte;
    buffers[1].size = 2u;
    buffers[1].data = &byte;
    document.buffers = buffers;
    document.buffers_count = 2;
    GltfAllocationBudget saturated(document, {});
    EXPECT_TRUE(saturated.Charge(accessor, kBudgetAllowance * 2u, 1u).empty());
}

TEST(GltfImport, ClipSchemaSetsTheClipSettings)
{
    const ClipLoad load = LoadClip(SwingClipWithExtras(R"({"clip": {"schemaVersion": 1, "loop": false,
        "speed": 1.25, "rootMotion": {"bone": "Mover", "rotation": false}, "translations": "restRelative"}})"),
                                   "swing.glb");
    ASSERT_TRUE(load.Loaded);
    const AnimationClipSettings& settings = load.Clip->GetSettings();
    EXPECT_EQ(settings.Loop, std::optional<bool>(false));
    EXPECT_EQ(settings.Speed, std::optional<float32>(1.25f));
    ASSERT_TRUE(settings.RootMotion.has_value());
    EXPECT_EQ(settings.RootMotion->Bone, "Mover");
    EXPECT_TRUE(settings.RootMotion->Translation) << "a part of the motion the file does not mention is on";
    EXPECT_FALSE(settings.RootMotion->Rotation);
    EXPECT_EQ(settings.Translations, ClipTranslationMode::RestRelative);
    EXPECT_EQ(TestLog::CountLinesContaining(load.Lines, "clip schema"), 0u);
}

TEST(GltfImport, ClipSchemaEventsImportAtTheirFramesTimes)
{
    // Swing is keyed ten times a second, so frame 3 is at 0.3 s and frame 7 at 0.7 s; the track is in time order.
    const ClipLoad load = LoadClip(SwingClipWithExtras(R"({"clip": {"schemaVersion": 1,
        "events": [{"frame": 7, "name": "land"}, {"frame": 3, "name": "hit"}]}})"),
                                   "swing.glb");
    ASSERT_TRUE(load.Loaded);
    const std::vector<AnimationEvent>& events = load.Clip->GetEventTrack().GetEvents();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].Name, "hit");
    EXPECT_FLOAT_EQ(events[0].Time, 0.3f);
    EXPECT_EQ(events[1].Name, "land");
    EXPECT_FLOAT_EQ(events[1].Time, 0.7f);
}

TEST(GltfImport, ClipSchemaOfAnUnknownVersionIsRefusedByNameAndTheClipLoads)
{
    const ClipLoad load = LoadClip(SwingClipWithExtras(R"({"clip": {"schemaVersion": 99, "loop": false,
        "events": [{"frame": 3, "name": "hit"}]}})"),
                                   "swing.glb");
    ExpectLoadedWithoutItsSchema(load);
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "clip schema"), 1u);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "clip schema");
    EXPECT_NE(refusal.find("animation 'Swing'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("schemaVersion 99"), std::string::npos) << refusal;
}

TEST(GltfImport, ClipSchemaWithAMalformedFieldIsRefusedByName)
{
    // Every field is well formed but the second event, which has no name.
    const ClipLoad load = LoadClip(SwingClipWithExtras(R"({"clip": {"schemaVersion": 1, "loop": false,
        "events": [{"frame": 3, "name": "hit"}, {"frame": 7}]}})"),
                                   "swing.glb");
    ExpectLoadedWithoutItsSchema(load);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "clip schema");
    EXPECT_NE(refusal.find("animation 'Swing'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("clip.events[1] has no name"), std::string::npos) << refusal;
}

TEST(GltfImport, ClipSchemaInExtrasNestedPastSixteenLevelsIsRefused)
{
    const ClipLoad atLimit = LoadClip(SwingClipWithExtras(ClipExtrasNested(16u)), "swing.glb");
    ASSERT_TRUE(atLimit.Loaded);
    EXPECT_EQ(atLimit.Clip->GetSettings().Loop, std::optional<bool>(false)) << "extras 16 levels deep are read";

    const ClipLoad pastLimit = LoadClip(SwingClipWithExtras(ClipExtrasNested(17u)), "swing.glb");
    ExpectLoadedWithoutItsSchema(pastLimit);
    const std::string refusal = TestLog::FirstLineContaining(pastLimit.Lines, "clip schema");
    EXPECT_NE(refusal.find("animation 'Swing'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("deeper than 16 levels"), std::string::npos) << refusal;
}

TEST(GltfImport, ClipSchemaInExtrasOverTheObjectBoundIsRefused)
{
    const ClipLoad atBound = LoadClip(SwingClipWithExtras(ClipExtrasOf(ModelExtras::kObjectBoundBytes)), "swing.glb");
    ASSERT_TRUE(atBound.Loaded);
    EXPECT_EQ(atBound.Clip->GetSettings().Loop, std::optional<bool>(false)) << "extras of 256 KiB are read";

    const ClipLoad overBound =
        LoadClip(SwingClipWithExtras(ClipExtrasOf(ModelExtras::kObjectBoundBytes + 1u)), "swing.glb");
    ExpectLoadedWithoutItsSchema(overBound);
    const std::string refusal = TestLog::FirstLineContaining(overBound.Lines, "clip schema");
    EXPECT_NE(refusal.find("animation 'Swing'"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("262145 bytes"), std::string::npos) << refusal;
}

TEST(GltfImport, ClipSchemaWithAFieldTheSchemaDoesNotDefineIsRefusedByName)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "loop": false, "looping": true}})");
    EXPECT_NE(read.Refusal.find(R"(clip has the field "looping")"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.Loop.has_value());
}

TEST(GltfImport, ClipSchemaRefusedAfterAValidFieldSetsNoField)
{
    // "loop" is read before "speed" (fields are read in key order); the refusal of "speed" discards it.
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "loop": false, "speed": "fast"}})");
    EXPECT_NE(read.Refusal.find("clip.speed is not a number"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.Loop.has_value());
}

TEST(GltfImport, ClipSchemaSpeedOfZeroIsRefused)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "speed": 0}})");
    EXPECT_NE(read.Refusal.find("clip.speed 0 is not greater than 0"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.Speed.has_value());
}

TEST(GltfImport, ClipSchemaSpeedThatRoundsToZeroAsAFloatIsRefused)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "speed": 1e-50}})");
    EXPECT_NE(read.Refusal.find("clip.speed 1e-50 rounds to 0 as a 32-bit float"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.Speed.has_value());
}

TEST(GltfImport, ClipSchemaRootMotionWithoutABoneIsRefused)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "rootMotion": {"translation": true}}})");
    EXPECT_NE(read.Refusal.find("clip.rootMotion names no bone"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.RootMotion.has_value());
}

TEST(GltfImport, ClipSchemaNameWithAControlCharacterIsRefused)
{
    const SchemaRead event = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 3, "name": "a\u0000b"}]}})");
    EXPECT_NE(event.Refusal.find("clip.events[0].name holds a control character"), std::string::npos) << event.Refusal;
    EXPECT_TRUE(event.Events.GetEvents().empty());

    const SchemaRead bone = ReadSchema(R"({"clip": {"schemaVersion": 1, "rootMotion": {"bone": "root\n"}}})");
    EXPECT_NE(bone.Refusal.find("clip.rootMotion.bone holds a control character"), std::string::npos) << bone.Refusal;
}

TEST(GltfImport, ClipSchemaExtrasWithAKeyTwiceInOneObjectAreRefused)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "loop": true, "loop": false}})");
    EXPECT_NE(read.Refusal.find(R"(the key "loop" twice in one object)"), std::string::npos) << read.Refusal;
    EXPECT_FALSE(read.Settings.Loop.has_value());
}

TEST(GltfImport, ClipSchemaWholeNumbersWrittenWithADecimalPointAreRead)
{
    const SchemaRead whole = ReadSchema(R"({"clip": {"schemaVersion": 1.0, "events": [{"frame": 3.0, "name": "hit"}]}})");
    ASSERT_TRUE(whole.Refusal.empty()) << whole.Refusal;
    ASSERT_EQ(whole.Events.GetEvents().size(), 1u);
    EXPECT_FLOAT_EQ(whole.Events.GetEvents()[0].Time, 0.3f);

    const SchemaRead fraction = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 2.5, "name": "hit"}]}})");
    EXPECT_NE(fraction.Refusal.find("clip.events[0].frame is not a whole number of 0 or more"), std::string::npos)
        << fraction.Refusal;
}

TEST(GltfImport, ClipSchemaEventAfterTheClipEndIsRefused)
{
    // Swing lasts one second at 10 frames per second: frame 10 is its last.
    const SchemaRead atEnd = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 10, "name": "end"}]}})");
    ASSERT_TRUE(atEnd.Refusal.empty()) << atEnd.Refusal;
    ASSERT_EQ(atEnd.Events.GetEvents().size(), 1u);
    EXPECT_FLOAT_EQ(atEnd.Events.GetEvents()[0].Time, 1.0f);

    const SchemaRead pastEnd = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 11, "name": "late"}]}})");
    EXPECT_NE(pastEnd.Refusal.find(R"(clip.events[0] ("late") is at frame 11, after the clip ends at frame 10)"),
              std::string::npos)
        << pastEnd.Refusal;
    EXPECT_TRUE(pastEnd.Events.GetEvents().empty());
}

TEST(GltfImport, ClipSchemaEventLessThanAFramePastTheEndIsRefused)
{
    // A clip keyed at 10 frames per second that ends at 1.06 s: its end is frame 10.6, so frame 11 (1.1 s) is after it.
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 11, "name": "late"}]}})",
                                       {ChannelKeyedAt(11u, 10.0)}, 1.06f);
    EXPECT_NE(read.Refusal.find("is at frame 11, after the clip ends at frame 10.6"), std::string::npos) << read.Refusal;
    EXPECT_TRUE(read.Events.GetEvents().empty());
}

TEST(GltfImport, ClipSchemaEventFramesUseTheRateOfTheChannelWithTheMostKeys)
{
    // The first channel is keyed twice a second, the second ten times: frame 3 is at 0.3 s.
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 3, "name": "hit"}]}})",
                                       {ChannelKeyedAt(3u, 2.0), ChannelKeyedAt(11u, 10.0)}, 1.0f);
    ASSERT_TRUE(read.Refusal.empty()) << read.Refusal;
    ASSERT_EQ(read.Events.GetEvents().size(), 1u);
    EXPECT_FLOAT_EQ(read.Events.GetEvents()[0].Time, 0.3f);
}

TEST(GltfImport, ClipSchemaRefusalQuotesAtMost64BytesOfFileText)
{
    const std::string key(1000u, 'k');
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, ")" + key + R"(": 1}})");
    const std::string quoted = "\"" + std::string(64u, 'k') + "\"... (1000 bytes)";
    EXPECT_NE(read.Refusal.find(quoted), std::string::npos) << read.Refusal;
    EXPECT_LT(read.Refusal.size(), 256u);
}

TEST(GltfImport, ClipSchemaSettingsAndEventsStayWithTheImportedClip)
{
    const ClipLoad source = LoadClip(SwingClipWithExtras(R"({"clip": {"schemaVersion": 1, "loop": false,
        "events": [{"frame": 3, "name": "hit"}]}})"),
                                     "swing.glb");
    ASSERT_TRUE(source.Loaded);
    ASSERT_EQ(source.Clip->GetEventTrack().GetEvents().size(), 1u);

    // The editable copy the animation window makes, saved as .anim, a format that holds neither.
    AnimationClip editable(GUID::Generate(), "swing.anim");
    editable.CopyFrom(*source.Clip);
    EXPECT_EQ(editable.GetChannels().size(), 1u);
    ExpectNoSettingsOrEvents(editable);
    Vector<uint8> saved;
    ASSERT_TRUE(editable.SaveToData(saved));
    AnimationClip reloaded(GUID::Generate(), "swing.anim");
    ASSERT_TRUE(reloaded.LoadFromData(saved));
    ExpectNoSettingsOrEvents(reloaded);

    // Undo restores editable data into whichever clip holds it, a clip read from glTF included.
    ASSERT_TRUE(editable.RestoreFromData(saved));
    ExpectNoSettingsOrEvents(editable);
    ASSERT_TRUE(source.Clip->RestoreFromData(saved));
    ExpectNoSettingsOrEvents(*source.Clip);
}

TEST(GltfImport, ClipSchemaSpeedLargerThanAFloatHoldsIsRefused)
{
    const SchemaRead tooLarge = ReadSchema(R"({"clip": {"schemaVersion": 1, "speed": 1e39}})");
    EXPECT_NE(tooLarge.Refusal.find("is larger than a 32-bit float holds"), std::string::npos) << tooLarge.Refusal;
    EXPECT_FALSE(tooLarge.Settings.Speed.has_value());

    const SchemaRead largest = ReadSchema(R"({"clip": {"schemaVersion": 1, "speed": 3.4e38}})");
    ASSERT_TRUE(largest.Refusal.empty()) << largest.Refusal;
    EXPECT_EQ(largest.Settings.Speed, std::optional<float32>(3.4e38f));
}

TEST(GltfImport, ClipSchemaInExtrasWithObjectsNestedPastSixteenLevelsIsRefused)
{
    const SchemaRead atLimit = ReadSchema(ClipExtrasNestedInObjects(16u));
    ASSERT_TRUE(atLimit.Refusal.empty()) << atLimit.Refusal;
    EXPECT_EQ(atLimit.Settings.Loop, std::optional<bool>(false));

    const SchemaRead pastLimit = ReadSchema(ClipExtrasNestedInObjects(17u));
    EXPECT_NE(pastLimit.Refusal.find("deeper than 16 levels"), std::string::npos) << pastLimit.Refusal;
    EXPECT_FALSE(pastLimit.Settings.Loop.has_value());
}

TEST(GltfImport, ClipSchemaKeysAreCheckedInTheObjectThatHoldsThem)
{
    // "rootMotion" twice in the clip, with the first one's object closed in between.
    const SchemaRead twice = ReadSchema(R"({"clip": {"rootMotion": {"bone": "root"}, "rootMotion": {"bone": "hips"},
        "schemaVersion": 1}})");
    EXPECT_NE(twice.Refusal.find(R"(the key "rootMotion" twice in one object)"), std::string::npos) << twice.Refusal;

    // "bone" in the closed "rootMotion" object and again in the extras object that holds the clip.
    const SchemaRead apart = ReadSchema(R"({"clip": {"rootMotion": {"bone": "root"}, "schemaVersion": 1}, "bone": 2})");
    ASSERT_TRUE(apart.Refusal.empty()) << apart.Refusal;
    ASSERT_TRUE(apart.Settings.RootMotion.has_value());
    EXPECT_EQ(apart.Settings.RootMotion->Bone, "root");
}

TEST(GltfImport, ClipSchemaEventOnTheLastFrameOfAFloatKeyedClipIsRead)
{
    // Key times are 32-bit floats, so the end frame, length x rate, lands a rounding error off a whole frame; an
    // event on the last frame is read and one on the next is refused.
    struct FloatKeyedClip
    {
        size_t LastFrame;
        double FramesPerSecond;
        std::vector<AnimChannel> Channels;
    };
    const FloatKeyedClip clips[] = {
        // Keyed on frames 0 to 29 at 24 frames per second: the end is just under frame 29.
        {29u, 24.0, {ChannelKeyedAt(30u, 24.0)}},
        // The channel with the most keys covers the first half and a two-key channel sets the length: past 1024 s
        // at 25 frames per second and past 2048 s at 30 the end is thousandths of a frame under the last frame.
        {25605u, 25.0, {ChannelKeyedAt(12803u, 25.0), ChannelEndingAt(KeyTime(25605u, 25.0))}},
        {61457u, 30.0, {ChannelKeyedAt(30729u, 30.0), ChannelEndingAt(KeyTime(61457u, 30.0))}},
    };
    for (const FloatKeyedClip& clip : clips)
    {
        const float duration = KeyTime(clip.LastFrame, clip.FramesPerSecond);
        const SchemaRead last = ReadSchema(ClipEventAt(clip.LastFrame), clip.Channels, duration);
        EXPECT_TRUE(last.Refusal.empty()) << clip.LastFrame << " at " << clip.FramesPerSecond << ": " << last.Refusal;
        const SchemaRead next = ReadSchema(ClipEventAt(clip.LastFrame + 1u), clip.Channels, duration);
        EXPECT_NE(next.Refusal.find("after the clip ends"), std::string::npos)
            << clip.LastFrame + 1u << " at " << clip.FramesPerSecond << ": " << next.Refusal;
    }
}

TEST(GltfImport, ClipSchemaRefusalPrintsTheClipEndAsAPlainNumber)
{
    const std::vector<AnimChannel> channels = {ChannelKeyedAt(12346u, 30.0)};
    const SchemaRead read = ReadSchema(ClipEventAt(12400u), channels, KeyTime(12345u, 30.0));
    EXPECT_NE(read.Refusal.find("is at frame 12400, after the clip ends at frame 12345 (30 frames per second)"),
              std::string::npos)
        << read.Refusal;
}

TEST(GltfImport, ClipSchemaExtrasFullOfObjectsAreReadInLinearTime)
{
    // The 256 KiB bound filled with empty objects, the input with the most objects per byte. The reader's passes
    // are linear in the text, so this reads in about a tenth of a second in DebugFast; a parse whose cost grows with
    // the square of the object count takes minutes.
    std::string extras = R"({"clip": {"schemaVersion": 1, "loop": false}, "vendor": [{})";
    constexpr std::string_view kNextObject = ",{}";
    constexpr std::string_view kClose = "]}";
    while (extras.size() + kNextObject.size() + kClose.size() <= ModelExtras::kObjectBoundBytes)
        extras += kNextObject;
    extras += kClose;
    ASSERT_LE(extras.size(), ModelExtras::kObjectBoundBytes);

    std::chrono::milliseconds budget{5000};
#if defined(GE_ENABLE_ASAN) && GE_ENABLE_ASAN
    budget *= 6;
#endif
    const auto start = std::chrono::steady_clock::now();
    const SchemaRead read = ReadSchema(extras);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    ASSERT_TRUE(read.Refusal.empty()) << read.Refusal;
    EXPECT_EQ(read.Settings.Loop, std::optional<bool>(false));
    RecordProperty("readMilliseconds", static_cast<int>(elapsed.count()));
    EXPECT_LT(elapsed, budget) << "read " << extras.size() << " bytes of empty objects in " << elapsed.count() << " ms";
}

TEST(GltfImport, ClipSchemaInExtrasArraysOneAfterAnotherDoNotNestDeeper)
{
    for (const auto& [arrays, inVendorObject] : {std::pair{16u, false}, std::pair{100u, true}})
    {
        const SchemaRead read = ReadSchema(ClipExtrasWithSiblingArrays(arrays, inVendorObject));
        EXPECT_TRUE(read.Refusal.empty()) << arrays << " arrays: " << read.Refusal;
        EXPECT_EQ(read.Settings.Loop, std::optional<bool>(false)) << arrays << " arrays";
    }
}

TEST(GltfImport, ClipSchemaEventAfterTheEndOfAVeryLongClipIsRefused)
{
    // 16 frames per second keeps every time exact in a float: the rate comes from a channel keyed at 0 and 1/16 s
    // (the first of the channels with the most keys), the length from one ending at the last frame. At 2^21 frames
    // four float epsilons of the end are one frame, at 2^22 two; the tolerance stays at half a frame.
    for (const size_t lastFrame : {size_t{1} << 21u, size_t{1} << 22u})
    {
        const float duration = KeyTime(lastFrame, 16.0);
        const std::vector<AnimChannel> channels = {ChannelEndingAt(KeyTime(1u, 16.0)), ChannelEndingAt(duration)};
        const SchemaRead last = ReadSchema(ClipEventAt(lastFrame), channels, duration);
        EXPECT_TRUE(last.Refusal.empty()) << lastFrame << ": " << last.Refusal;
        const SchemaRead next = ReadSchema(ClipEventAt(lastFrame + 1u), channels, duration);
        EXPECT_NE(next.Refusal.find("after the clip ends"), std::string::npos)
            << lastFrame + 1u << ": " << next.Refusal;
    }
}

TEST(GltfImport, ClipSchemaRefusalPrintsTheFileFrameInItsShortestForm)
{
    const SchemaRead read = ReadSchema(R"({"clip": {"schemaVersion": 1, "events": [{"frame": 1e300, "name": "e"}]}})");
    EXPECT_NE(read.Refusal.find("is at frame 1e+300, after the clip ends at frame 10 (10 frames per second)"),
              std::string::npos)
        << read.Refusal;
    EXPECT_LT(read.Refusal.size(), 160u);
}


// One triangle, (1,0,0), (0,1,0), (0,0,1), drawn by two nodes: the first moved 1 along +X, the
// second 2 along +Y and turned 180 degrees about Y.
constexpr std::string_view kTwoNodesShareOneMesh = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"mesh": 0, "translation": [1, 0, 0]},
            {"mesh": 0, "translation": [0, 2, 0], "rotation": [0, 1, 0, 0]}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

TEST(GltfImport, EveryNodeThatDrawsAMeshPlacesIt)
{
    ModelAsset asset(GUID::Generate(), "shared.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kTwoNodesShareOneMesh), FbxLoaderOptions{}));
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    const Mesh& mesh = asset.GetMesh(0);

    // The default import mirrors X: the first node sits at -1 on X, the turn about Y stays a turn about Y.
    EXPECT_EQ(mesh.SourceNodeIndex, 0);
    EXPECT_FLOAT_EQ(mesh.SourceNodeTransform[12], -1.0f);
    ASSERT_EQ(mesh.ExtraPlacements.size(), 1u);
    const MeshPlacement& second = mesh.ExtraPlacements[0];
    EXPECT_EQ(second.SourceNodeIndex, 1);
    EXPECT_NEAR(second.SourceNodeTransform[0], -1.0f, 1e-6f);
    EXPECT_NEAR(second.SourceNodeTransform[10], -1.0f, 1e-6f);
    EXPECT_FLOAT_EQ(second.SourceNodeTransform[12], 0.0f);
    EXPECT_FLOAT_EQ(second.SourceNodeTransform[13], 2.0f);

    // The model's box holds the triangle at both nodes: [-2,0,0]..[-1,1,1] and [0,2,-1]..[1,3,0].
    float minimum[3];
    float maximum[3];
    asset.GetBoundingBox(minimum, maximum);
    EXPECT_NEAR(minimum[0], -2.0f, 1e-6f);
    EXPECT_NEAR(minimum[1], 0.0f, 1e-6f);
    EXPECT_NEAR(minimum[2], -1.0f, 1e-6f);
    EXPECT_NEAR(maximum[0], 1.0f, 1e-6f);
    EXPECT_NEAR(maximum[1], 3.0f, 1e-6f);
    EXPECT_NEAR(maximum[2], 1.0f, 1e-6f);
}

// Three meshes with the triangle of kTwoNodesShareOneMesh. One node moved 10 along +X uses 'Body'. No node uses
// 'Hair' or 'Cape'. NODES is replaced by the nodes of the file.
constexpr std::string_view kMeshesThatNoNodeUses = R"({
  "asset": {"version": "2.0"},
  NODES
  "meshes": [{"name": "Hair", "primitives": [{"attributes": {"POSITION": 0}}]},
             {"name": "Body", "primitives": [{"attributes": {"POSITION": 0}}]},
             {"name": "Cape", "primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}]
})";

struct InfoLoad
{
    ModelAsset Asset{GUID::Generate(), "no_node.gltf"};
    bool Loaded = false;
    std::vector<std::string> Lines;
};

// Loads `json` as "no_node.gltf" with default import options, and keeps the lines logged at Info and above.
void LoadWithInfoLines(std::string_view json, InfoLoad& load)
{
    TestLog::ScopedEngineLogCapture capture(&load.Lines, Logger::LogLevel::Info);
    Logger::Log::Info("GltfImportTests sink is live");
    load.Loaded = ModelAssetFbxTestAccess::LoadGltf(load.Asset, Bytes(json), FbxLoaderOptions{});
    Logger::Log::Flush();
}

// glTF draws a mesh only where a node uses it. The meshes that no node uses are not imported, so nothing is
// drawn at the origin of the model, and one line names the file, their count and the first of them.
TEST(GltfImport, MeshesThatNoNodeUsesAreLeftOutAndNamedOnce)
{
    InfoLoad load;
    LoadWithInfoLines(ReplacePlaceholder(kMeshesThatNoNodeUses, "NODES",
                                         R"("scene": 0, "scenes": [{"nodes": [0]}],
                                            "nodes": [{"mesh": 1, "translation": [10, 0, 0]}],)"),
                      load);
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    ASSERT_TRUE(load.Loaded);
    ASSERT_EQ(load.Asset.GetMeshCount(), 1u);
    EXPECT_EQ(load.Asset.GetMesh(0).Name, "Body");
    EXPECT_EQ(load.Asset.GetMesh(0).SourceNodeIndex, 0);

    // Mirror X puts the node at -10: the box is the triangle there alone, [-11, -10] on X.
    float minimum[3];
    float maximum[3];
    load.Asset.GetBoundingBox(minimum, maximum);
    EXPECT_NEAR(minimum[0], -11.0f, 1e-6f);
    EXPECT_NEAR(maximum[0], -10.0f, 1e-6f);

    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "of its meshes"), 1u);
    const std::string line = TestLog::FirstLineContaining(load.Lines, "of its meshes");
    EXPECT_NE(line.find("glTF 'no_node.gltf': no node uses 2 of its meshes, the first mesh 0 ('Hair')"),
              std::string::npos)
        << line;
    EXPECT_NE(ModelAssetFbxTestAccess::ParseOptionsHash(load.Asset), UnsaltedGltfParseOptionsHash());
}

// A file in which no node uses a mesh keeps every mesh at the origin of the model: nothing else can be meant.
TEST(GltfImport, AFileInWhichNoNodeUsesAMeshKeepsEveryMesh)
{
    for (const std::string_view nodes : {std::string_view{}, std::string_view{R"("nodes": [{"name": "Empty"}],)"}})
    {
        SCOPED_TRACE(nodes);
        InfoLoad load;
        LoadWithInfoLines(ReplacePlaceholder(kMeshesThatNoNodeUses, "NODES", nodes), load);
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        ASSERT_TRUE(load.Loaded);
        ASSERT_EQ(load.Asset.GetMeshCount(), 3u);
        EXPECT_EQ(load.Asset.GetMesh(0).Name, "Hair");
        EXPECT_EQ(load.Asset.GetMesh(2).Name, "Cape");
        EXPECT_EQ(TestLog::CountLinesContaining(load.Lines, "of its meshes"), 0u);
        EXPECT_EQ(ModelAssetFbxTestAccess::ParseOptionsHash(load.Asset), UnsaltedGltfParseOptionsHash());
    }
}

// A mesh that no node uses is not charged to the file's budget: its POSITION of 2^26 elements without a buffer
// view would be refused, but the node uses only the three elements of mesh 0.
TEST(GltfImport, AMeshThatNoNodeUsesIsNotChargedToTheBudget)
{
    std::string json = PrimitivesSharingASparsePosition(1u, 67108864u);
    const std::string_view meshes = R"("meshes": [)";
    const size_t at = json.find(meshes);
    ASSERT_NE(at, std::string::npos);
    json.insert(at + meshes.size(), R"({"name": "Body", "primitives": [{"attributes": {"POSITION": 1}}]}, )");
    const std::string_view accessors = R"("accessors": [)";
    const size_t accessorsAt = json.find(accessors);
    ASSERT_NE(accessorsAt, std::string::npos);
    const std::string_view accessorsEnd = "\n  }]";
    const size_t firstEnd = json.find(accessorsEnd, accessorsAt);
    ASSERT_NE(firstEnd, std::string::npos);
    json.insert(firstEnd + accessorsEnd.size() - 1, R"(, {"componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 0, 0],
      "sparse": {"count": 1, "indices": {"bufferView": 0, "componentType": 5121}, "values": {"bufferView": 1}}})");
    const ModelLoad load = LoadModel(json, "unused_past_the_budget.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_TRUE(load.Loaded) << TestLog::FirstLineContaining(load.Lines, "unused_past_the_budget.gltf");

    // Control: the same file with a second node that uses mesh 1 is refused by the budget.
    const ModelLoad used = LoadModel(ReplacePlaceholder(json, R"("nodes": [{"mesh": 0}])", R"("nodes": [{"mesh": 0}, {"mesh": 1}])"),
                                     "used_past_the_budget.gltf");
    EXPECT_FALSE(used.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(used.Lines, "used_past_the_budget.gltf");
    EXPECT_NE(refusal.find("primitive 0 of mesh 1 has an accessor for POSITION (accessor 0) whose 67108864 elements"),
              std::string::npos)
        << refusal;
}


// A reversed parent chain one level past the depth limit, and the 2 MB chain of 100 000 levels, are
// refused by depth before cgltf_validate walks every node's ancestors, naming the file and the limit.
TEST(GltfImport, NodeHierarchyPastTheDepthLimitIsRefused)
{
    for (const size_t depth : {kMaxGltfNodeDepth + 1, size_t{100000}}) {
        SCOPED_TRACE(depth);
        const ModelLoad load = LoadModel(TriangleUnderParentChain(depth), "deep_hierarchy.gltf");
        ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
        EXPECT_FALSE(load.Loaded);
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "deep_hierarchy.gltf");
        EXPECT_NE(refusal.find("more than " + std::to_string(kMaxGltfNodeDepth) + " levels"), std::string::npos)
            << refusal;
    }
}

// A hierarchy at the depth limit loads: the rest pose is built without recursion, so the depth
// costs no stack.
TEST(GltfImport, NodeHierarchyAtTheDepthLimitLoads)
{
    const Mesh mesh = LoadOnlyMesh(TriangleUnderParentChain(kMaxGltfNodeDepth), "deep_hierarchy.gltf");
    EXPECT_EQ(mesh.Vertices.size(), 3u);
}

// cgltf allocates a base64 data URI buffer's declared byteLength before it decodes the payload: a
// buffer that declares 2 GiB over a 100-character payload is refused before that allocation, with
// the declared and decodable sizes named.
TEST(GltfImport, DataUriBufferDeclaringMoreThanItsPayloadIsRefused)
{
    const std::string json = R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 2147483648, "uri": "data:application/octet-stream;base64,)" +
                           std::string(100, 'A') + R"("}]
})";
    const ModelLoad load = LoadModel(json, "oversized_data_uri.gltf");
    ASSERT_EQ(TestLog::CountLinesContaining(load.Lines, "sink is live"), 1u);
    EXPECT_FALSE(load.Loaded);
    const std::string refusal = TestLog::FirstLineContaining(load.Lines, "oversized_data_uri.gltf");
    EXPECT_NE(refusal.find("buffer 0 declares a byteLength of 2147483648 bytes, but its base64 data URI decodes to 75"),
              std::string::npos)
        << refusal;
}

// Static meshes sharing a material merge into one mesh whose indices are uint32; a group whose
// merged vertex count passes the limit stays unmerged, with a warning naming the model and the material.
// The limit is lowered here to the size of a few triangles, so no geometry of 2^32 vertices is built.
TEST(GltfImport, StaticMergePastTheVertexLimitLeavesTheGroupUnmerged)
{
    constexpr size_t kTriangles = 32;
    constexpr size_t kMergedVertices = kTriangles * 3;
    const auto triangles = [] {
        Vector<Mesh> meshes(kTriangles);
        for (Mesh& mesh : meshes) {
            mesh.Vertices.resize(3);
            mesh.Indices = {0, 1, 2};
        }
        return meshes;
    };

    Vector<Mesh> atTheLimit = triangles();
    MergeStaticPrimitivesByMaterial(atTheLimit, "merge.gltf", kMergedVertices);
    ASSERT_EQ(atTheLimit.size(), 1u);
    EXPECT_EQ(atTheLimit[0].Vertices.size(), kMergedVertices);
    EXPECT_EQ(atTheLimit[0].Indices.back(), kMergedVertices - 1);

    Vector<Mesh> pastTheLimit = triangles();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        MergeStaticPrimitivesByMaterial(pastTheLimit, "merge.gltf", kMergedVertices - 1);
        Logger::Log::Flush();
    }
    EXPECT_EQ(pastTheLimit.size(), kTriangles);
    const std::string warning = TestLog::FirstLineContaining(lines, "merge.gltf");
    EXPECT_NE(warning.find("the 32 static primitives of material 0 are not merged"), std::string::npos) << warning;
}

// An .anim file that is not JSON, or whose key holds a value of the wrong type, is refused with the
// file and the place or the field named, and never throws: the web build has no exception catching.
TEST(AnimationClipEditableData, AnUnreadableAnimFileIsRefusedNamingThePlaceOrTheField)
{
    const ClipLoad truncated = LoadClip(R"({"version": 1, "channels": [ truncated)", "Clips/Truncated.anim");
    EXPECT_FALSE(truncated.Loaded);
    const std::string notJson = TestLog::FirstLineContaining(truncated.Lines, "Truncated.anim");
    EXPECT_NE(notJson.find("'Clips/Truncated.anim' is not loaded: it is not JSON (parse error at line 1, column"),
              std::string::npos)
        << notJson;

    const ClipLoad mistyped =
        LoadClip(R"({"channels": [{"keys": [{"time": 0, "rotation": [0, "a", 0, 1]}]}]})", "Clips/Mistyped.anim");
    EXPECT_FALSE(mistyped.Loaded);
    const std::string field = TestLog::FirstLineContaining(mistyped.Lines, "Mistyped.anim");
    EXPECT_NE(field.find("'channels[0].keys[0].rotation[1]' is a string; write it as a number"), std::string::npos)
        << field;
}

// An .anim keyframe's tangentBroken field is a uint8 bitmask: out-of-range integers, negative
// values, fractional or float-formatted numbers, and non-numbers are refused with the field named,
// while omitted and 0..255 whole-number masks load and round-trip intact.
TEST(AnimationClipEditableData, InvalidTangentBrokenValuesAreRefusedAndValidByteMasksLoad)
{
    struct InvalidCase
    {
        std::string_view JsonValue;
        std::string_view ExpectedRefusal;
    };
    const InvalidCase invalidCases[] = {
        {"256", "'channels[0].keys[0].tangentBroken' is 256; write it as a whole number from 0 to 255"},
        {"65535", "'channels[0].keys[0].tangentBroken' is 65535; write it as a whole number from 0 to 255"},
        {"-1", "'channels[0].keys[0].tangentBroken' is -1; write it as a whole number from 0 to 255"},
        {"1.5",
         "'channels[0].keys[0].tangentBroken' is 1.5; write it as a whole number with no decimal point or exponent, "
         "from 0 to 255"},
        {"1.0",
         "'channels[0].keys[0].tangentBroken' is 1.0; write it as a whole number with no decimal point or exponent, "
         "from 0 to 255"},
        {"1e2",
         "'channels[0].keys[0].tangentBroken' is 100.0; write it as a whole number with no decimal point or exponent, "
         "from 0 to 255"},
        {"true", "'channels[0].keys[0].tangentBroken' is true or false; write it as a whole number from 0 to 255"},
        {R"("1")", "'channels[0].keys[0].tangentBroken' is a string; write it as a whole number from 0 to 255"},
        {"null", "'channels[0].keys[0].tangentBroken' is null; write it as a whole number from 0 to 255"},
        {"[]", "'channels[0].keys[0].tangentBroken' is an array; write it as a whole number from 0 to 255"},
        {"{}", "'channels[0].keys[0].tangentBroken' is an object; write it as a whole number from 0 to 255"},
    };
    for (const InvalidCase& invalidCase : invalidCases)
    {
        SCOPED_TRACE(std::string(invalidCase.JsonValue));
        const std::string json = R"({"channels": [{"keys": [{"time": 0, "tangentBroken": )" +
                                 std::string(invalidCase.JsonValue) + R"(}]}]})";
        const ClipLoad load = LoadClip(json, "Clips/BadTangentBroken.anim");
        EXPECT_FALSE(load.Loaded);
        EXPECT_TRUE(load.Clip->GetChannels().empty());
        const std::string refusal = TestLog::FirstLineContaining(load.Lines, "BadTangentBroken.anim");
        EXPECT_NE(refusal.find(invalidCase.ExpectedRefusal), std::string::npos) << refusal;
    }

    const ClipLoad omitted = LoadClip(R"({"channels": [{"keys": [{"time": 0}]}]})", "Clips/DefaultTangentBroken.anim");
    ASSERT_TRUE(omitted.Loaded);
    ASSERT_EQ(omitted.Clip->GetChannels().size(), 1u);
    ASSERT_EQ(omitted.Clip->GetChannels()[0].keys.size(), 1u);
    EXPECT_EQ(omitted.Clip->GetChannels()[0].keys[0].tangentBroken, uint8{0});

    for (const uint8 expectedMask : {uint8{0}, uint8{15}, uint8{255}})
    {
        SCOPED_TRACE(static_cast<unsigned>(expectedMask));
        const std::string json = R"({"channels": [{"keys": [{"time": 0, "tangentBroken": )" +
                                 std::to_string(expectedMask) + R"(}]}]})";
        const ClipLoad load = LoadClip(json, "Clips/ValidTangentBroken.anim");
        ASSERT_TRUE(load.Loaded);
        ASSERT_EQ(load.Clip->GetChannels().size(), 1u);
        ASSERT_EQ(load.Clip->GetChannels()[0].keys.size(), 1u);
        EXPECT_EQ(load.Clip->GetChannels()[0].keys[0].tangentBroken, expectedMask);

        Vector<uint8> saved;
        ASSERT_TRUE(load.Clip->SaveToData(saved));
        AnimationClip reloaded(GUID::Generate(), "Clips/ValidTangentBroken.anim");
        ASSERT_TRUE(reloaded.LoadFromData(saved));
        ASSERT_EQ(reloaded.GetChannels().size(), 1u);
        ASSERT_EQ(reloaded.GetChannels()[0].keys.size(), 1u);
        EXPECT_EQ(reloaded.GetChannels()[0].keys[0].tangentBroken, expectedMask);
    }
}

// A pose clip has one key per channel at time 0. The model load registers it as a clip of length 0.
TEST(GltfImport, PoseClipWithOneKeyAtTimeZeroIsRegistered)
{
    constexpr std::string_view kPoseModel = R"({"asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Hips", "mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 1, "type": "SCALAR", "min": [0], "max": [0]},
                {"bufferView": 2, "componentType": 5126, "count": 1, "type": "VEC3"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 4},
                  {"buffer": 0, "byteOffset": 40, "byteLength": 12}],
  "buffers": [{"byteLength": 52, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAAA/AAAAAA=="}],
  "animations": [{"name": "Sit_Floor_Pose", "samplers": [{"input": 1, "output": 2}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}]})";
    ModelAsset asset(GUID::Generate(), "Rogue_Hooded.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kPoseModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "failed to load embedded glTF clip"), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no length and no key"), 0u);

    auto& clips = Engine::Renderer::ClipStore::Instance();
    const uint32 clipIndex = clips.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(asset.GetGUID(), 0));
    ASSERT_NE(clipIndex, 0u) << "the pose clip is not in the ClipStore";
    const auto clip = clips.Get(clipIndex);
    ASSERT_NE(clip, nullptr);
    EXPECT_FALSE(clip->IsEmpty());
    EXPECT_EQ(clip->GetDuration(), 0.0f);
    ASSERT_EQ(clip->GetChannels().size(), 1u);
    ASSERT_EQ(clip->GetChannels()[0].keys.size(), 1u);
    EXPECT_FLOAT_EQ(clip->GetChannels()[0].keys[0].translation[1], 0.5f);
}

namespace
{
// Three clips move one node along X and Y by 1, 2 and 3. The node's name is not UTF-8.
constexpr std::string_view kThreeClips = R"({"asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Hips\ud800", "mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 1, "componentType": 5126, "count": 2, "type": "SCALAR", "min": [0], "max": [1]},
                {"bufferView": 2, "componentType": 5126, "count": 2, "type": "VEC3"},
                {"bufferView": 2, "byteOffset": 24, "componentType": 5126, "count": 2, "type": "VEC3"},
                {"bufferView": 2, "byteOffset": 48, "componentType": 5126, "count": 2, "type": "VEC3"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 8},
                  {"buffer": 0, "byteOffset": 44, "byteLength": 72}],
  "buffers": [{"byteLength": 116, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AACAPwAAAAAAAAAAAAAAAAAAAAAAAABAAAAAQAAAAAAAAAAAAAAAAAAAAAAAAEBAAABAQAAAAAA="}],
  "animations": [{"name": "Hop", "samplers": [{"input": 1, "output": 2}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]},
                 {"name": "Skip", "samplers": [{"input": 1, "output": 3}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]},
                 {"name": "Jump", "samplers": [{"input": 1, "output": 4}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}]})";

// The clip that the load of `model` stored for the animation at `index`; null when there is none.
std::shared_ptr<AnimationClip> StoredClip(const ModelAsset& model, uint32 index)
{
    auto& clips = Engine::Renderer::ClipStore::Instance();
    const uint32 clipIndex = clips.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(model.GetGUID(), index));
    return clipIndex != 0u ? clips.Get(clipIndex) : nullptr;
}
} // namespace

// Each time the file is opened, one warning names the node whose name is not UTF-8.
TEST(GltfImport, AModelLoadOpensItsFileOnceForAllItsClips)
{
    ModelAsset asset(GUID::Generate(), "three_clips.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kThreeClips), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "are not UTF-8"), 1u) << "a clip opened the file again";

    // Each clip lifts the node to its own height.
    uint64 lastStamp = 0u;
    for (uint32 index = 0; index < 3u; ++index)
    {
        const std::shared_ptr<AnimationClip> clip = StoredClip(asset, index);
        ASSERT_NE(clip, nullptr) << "clip " << index;
        EXPECT_EQ(clip->GetState(), AssetState::Loaded);
        EXPECT_EQ(clip->GetSelectedAnimationIndex(), index);
        ASSERT_EQ(clip->GetChannels().size(), 1u) << "clip " << index;
        ASSERT_EQ(clip->GetChannels()[0].keys.size(), 2u) << "clip " << index;
        EXPECT_FLOAT_EQ(clip->GetChannels()[0].keys[1].translation[1], static_cast<float>(index + 1u));
        // The tables that bind a clip to a rig read it again when its stamp changes.
        EXPECT_NE(clip->GetChannelsStamp(), 0u) << "clip " << index;
        EXPECT_NE(clip->GetChannelsStamp(), lastStamp) << "clip " << index;
        lastStamp = clip->GetChannelsStamp();
    }
}

// A clip that keeps the default axes moves its node away from a mesh that the import turned.
TEST(GltfImport, TheClipsOfAModelTakeTheImportAxesOfTheModel)
{
    FbxLoaderOptions mirrored;
    mirrored.Axis.MirrorAxis[0] = true;
    FbxLoaderOptions unmirrored;
    unmirrored.Axis.MirrorAxis[0] = false;
    ModelAsset mirroredModel(GUID::Generate(), "mirrored_clips.gltf");
    ModelAsset unmirroredModel(GUID::Generate(), "unmirrored_clips.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(mirroredModel, Bytes(kThreeClips), mirrored));
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(unmirroredModel, Bytes(kThreeClips), unmirrored));
    for (uint32 index = 0; index < 3u; ++index)
    {
        const std::shared_ptr<AnimationClip> mirroredClip = StoredClip(mirroredModel, index);
        const std::shared_ptr<AnimationClip> unmirroredClip = StoredClip(unmirroredModel, index);
        ASSERT_TRUE(mirroredClip && unmirroredClip) << "clip " << index;
        const float distance = static_cast<float>(index + 1u);
        EXPECT_FLOAT_EQ(std::abs(mirroredClip->GetChannels()[0].keys[1].translation[0]), distance);
        EXPECT_FLOAT_EQ(mirroredClip->GetChannels()[0].keys[1].translation[0],
                        -unmirroredClip->GetChannels()[0].keys[1].translation[0])
            << "clip " << index;
    }
}

// A channel with no target node gives its clip nothing to move.
TEST(GltfImport, AModelLoadsWithoutTheClipThatHasNoChannel)
{
    constexpr std::string_view kTarget = R"("target": {"node": 0, "path")";
    std::string json(kThreeClips);
    const size_t second = json.find(kTarget, json.find(kTarget) + 1u);
    ASSERT_NE(second, std::string::npos);
    json.replace(second, kTarget.size(), R"("target": {"path")");
    ModelAsset asset(GUID::Generate(), "clip_without_a_channel.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "failed to load embedded glTF clip"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "failed to load embedded glTF clip 1"), 1u);
    EXPECT_NE(StoredClip(asset, 0u), nullptr);
    EXPECT_EQ(StoredClip(asset, 1u), nullptr);
    EXPECT_NE(StoredClip(asset, 2u), nullptr);
}

// An animation with no key has no length. The model load refuses it and says why and what to do.
TEST(GltfImport, AnimationWithNoKeyIsRefusedWithItsCause)
{
    constexpr std::string_view kEmptyModel = R"({"asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Hips", "mesh": 0}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 1]},
                {"componentType": 5126, "count": 0, "type": "SCALAR"},
                {"componentType": 5126, "count": 0, "type": "VEC3"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}],
  "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/"}],
  "animations": [{"name": "Empty_Take", "samplers": [{"input": 1, "output": 2}],
                  "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]}]})";
    ModelAsset asset(GUID::Generate(), "Rogue_Hooded.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(kEmptyModel), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "failed to load embedded glTF clip"), 0u);
    const std::string refusal = TestLog::FirstLineContaining(lines, "Empty_Take");
    EXPECT_NE(refusal.find("animation 'Empty_Take' of 'Rogue_Hooded' has no length and no key, so it cannot play. "
                           "Add a key to it in the source file, or delete it there."),
              std::string::npos)
        << refusal;
    EXPECT_EQ(Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(
                  ModelAsset::DeriveEmbeddedClipGuid(asset.GetGUID(), 0)),
              0u);
}

namespace
{

// The text of an authored model of the capture project, from its staged mirror (StageTestAssets).
std::string ReadAuthoredClipModel(std::string_view fileName)
{
    const std::filesystem::path file = GameEngine::TestPaths::StagedRoot() /
                                       "Tests/EditorHarness/rg2-gate1-content/Assets/Models/AuthoredClips" / fileName;
    String text;
    EXPECT_TRUE(ReadFileTextShared(file, text)) << file;
    return text;
}

} // namespace

// The rigid model of the bone socket captures: four nodes with no skin (Base holds Arm and Lid, Arm holds Claw), one
// mesh each, and two node clips. Swing turns Arm and Claw; Lift moves Lid alone.
TEST(GltfImport, TheAuthoredRigidNodeClipsModelHasFourNodesAndTwoNodeClips)
{
    ModelAsset asset(GUID::Generate(), "RigidNodeClips.gltf");
    const Animation::SkeletonData& skeleton = ImportNodeSkeleton(asset, ReadAuthoredClipModel("RigidNodeClips.gltf"));
    EXPECT_EQ(skeleton.BoneKeys, (std::vector<std::string>{"Base", "Arm", "Claw", "Lid"}));
    EXPECT_EQ(skeleton.Parent, (std::vector<int32>{-1, 0, 1, 0}));
    EXPECT_EQ(skeleton.SkinJointCount, 0u);
    EXPECT_EQ(asset.GetMeshCount(), 4u);

    struct ExpectedClip
    {
        float Duration;
        std::vector<std::pair<std::string, AnimPath>> Channels;
    };
    const std::vector<ExpectedClip> expected = {
        {2.0f, {{"Arm", AnimPath::Rotation}, {"Claw", AnimPath::Rotation}}},
        {1.0f, {{"Lid", AnimPath::Translation}}},
    };
    ASSERT_EQ(asset.GetEmbeddedClipGuids().size(), expected.size());
    auto& clips = Engine::Renderer::ClipStore::Instance();
    for (uint32 index = 0; index < expected.size(); ++index)
    {
        const uint32 clipIndex = clips.GetIndexIfPresent(ModelAsset::DeriveEmbeddedClipGuid(asset.GetGUID(), index));
        ASSERT_NE(clipIndex, 0u) << "clip " << index;
        const auto clip = clips.Get(clipIndex);
        ASSERT_NE(clip, nullptr);
        EXPECT_FLOAT_EQ(clip->GetDuration(), expected[index].Duration) << "clip " << index;
        std::vector<std::pair<std::string, AnimPath>> channels;
        for (const AnimChannel& channel : clip->GetChannels())
            channels.emplace_back(channel.targetName, channel.path);
        EXPECT_EQ(channels, expected[index].Channels) << "clip " << index;
    }
}

// The morph model of the bone socket guard captures: one quad with the morph target Bulge (its two top vertices move
// 0.5 along +Y) at weight 0, and the clip Pulse, which keys the target's weight.
TEST(GltfImport, TheAuthoredMorphWeightClipModelHasOneMorphTargetAndAWeightsClip)
{
    ModelAsset asset(GUID::Generate(), "MorphWeightClip.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(ReadAuthoredClipModel("MorphWeightClip.gltf")),
                                                      FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_EQ(asset.GetMeshCount(), 1u);
    const Mesh& mesh = asset.GetMesh(0);
    ASSERT_EQ(mesh.MorphTargets.size(), 1u);
    EXPECT_EQ(mesh.MorphTargets[0].Name, "Bulge");
    EXPECT_EQ(mesh.MorphTargets[0].VertexIndices, (Vector<uint32>{2u, 3u}));
    EXPECT_EQ(mesh.MorphTargets[0].PositionDeltas, (Vector<float>{0.0f, 0.5f, 0.0f, 0.0f, 0.5f, 0.0f}));
    EXPECT_EQ(mesh.MorphTargetDefaultWeights, (Vector<float>{0.0f}));
    EXPECT_EQ(asset.GetAnimationNames(), (Vector<String>{"Pulse"}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "skipped"), 0u);
}

// Pulse keys Bulge 0, 1, 0 at 0, 0.5 and 1 s. Its channel binds to the node and the name of the model's target, and
// plays the authored weights between the keys too.
TEST(GltfImport, TheAuthoredPulseClipPlaysBulgeAtItsWeights)
{
    const Vector<uint8> bytes = Bytes(ReadAuthoredClipModel("MorphWeightClip.gltf"));
    ModelAsset asset(GUID::Generate(), "MorphWeightClip.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, bytes, FbxLoaderOptions{}));
    AnimationClip clip(GUID::Generate(), "MorphWeightClip.gltf");
    ASSERT_TRUE(clip.LoadFromData(bytes));

    ASSERT_EQ(clip.GetChannels().size(), 1u);
    const AnimChannel& bulge = clip.GetChannels()[0];
    const Mesh& mesh = asset.GetMesh(0);
    EXPECT_EQ(bulge.path, AnimPath::MorphWeight);
    EXPECT_EQ(bulge.targetName, mesh.MorphTargets[0].Name);
    EXPECT_EQ(bulge.targetNameId, HashStringId(mesh.MorphTargets[0].Name));
    EXPECT_EQ(static_cast<int32>(bulge.boneIndex), mesh.SourceNodeIndex);
    EXPECT_FLOAT_EQ(clip.GetDuration(), 1.0f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(bulge, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(bulge, 0.25f), 0.5f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(bulge, 0.5f), 1.0f);
}

namespace
{

struct CubeBufferData
{
    std::string PositionsBin;
    std::string NormalsBin;
    std::string IndicesBin;
    size_t VertexCount = 0;
};

CubeBufferData PackUnitCubeBuffers(bool indexed)
{
    const std::array<TestUtils::UnitCubeFace, 6> faces = TestUtils::RightHandedUnitCubeFaces();
    CubeBufferData data{};
    if (indexed)
    {
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
        {
            const TestUtils::UnitCubeFace& face = faces[faceIndex];
            const uint16_t baseVertex = static_cast<uint16_t>(faceIndex * 4u);
            for (const Mathematics::Vector3& corner : face.Corners)
            {
                TestFiles::AppendVector3Bytes(data.PositionsBin, corner);
                TestFiles::AppendVector3Bytes(data.NormalsBin, face.Normal);
            }
            constexpr std::array<uint16_t, 6> kQuadTriangles = {0u, 1u, 2u, 0u, 2u, 3u};
            for (const uint16_t cornerOffset : kQuadTriangles)
                TestFiles::AppendUint16Bytes(data.IndicesBin, static_cast<uint16_t>(baseVertex + cornerOffset));
        }
        data.VertexCount = faces.size() * 4u;
    }
    else
    {
        constexpr std::array<size_t, 6> kQuadTriangles = {0u, 1u, 2u, 0u, 2u, 3u};
        for (const TestUtils::UnitCubeFace& face : faces)
        {
            for (const size_t cornerIndex : kQuadTriangles)
            {
                TestFiles::AppendVector3Bytes(data.PositionsBin, face.Corners[cornerIndex]);
                TestFiles::AppendVector3Bytes(data.NormalsBin, face.Normal);
            }
        }
        data.VertexCount = faces.size() * 6u;
    }
    return data;
}

// A closed unit cube GLB with explicit outward normals, either indexed (24 vertices, 36 indices)
// or non-indexed (36 vertices, no index accessor).
std::string ClosedCubeGlb(bool indexed)
{
    const CubeBufferData data = PackUnitCubeBuffers(indexed);
    const size_t positionsBytes = data.PositionsBin.size();
    const size_t normalsBytes = data.NormalsBin.size();
    const size_t indicesBytes = data.IndicesBin.size();
    std::string bin = data.PositionsBin + data.NormalsBin + data.IndicesBin;

    std::string json =
        std::string(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
                    R"("nodes":[{"name":"Cube","mesh":0}],"materials":[{"name":"Mat"}],)"
                    R"("meshes":[{"name":"Cube","primitives":[{"attributes":{"POSITION":0,"NORMAL":1})");
    if (indexed)
        json += R"(,"indices":2)";
    json += R"(,"material":0}]}],"accessors":[{"bufferView":0,"componentType":5126,"count":)" +
            std::to_string(data.VertexCount) +
            R"(,"type":"VEC3","min":[-1,-1,-1],"max":[1,1,1]},{"bufferView":1,"componentType":5126,"count":)" +
            std::to_string(data.VertexCount) + R"(,"type":"VEC3"})";
    if (indexed)
        json += R"(,{"bufferView":2,"componentType":5123,"count":36,"type":"SCALAR"})";
    json += R"(],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":)" + std::to_string(positionsBytes) +
            R"(},{"buffer":0,"byteOffset":)" + std::to_string(positionsBytes) + R"(,"byteLength":)" +
            std::to_string(normalsBytes) + "}";
    if (indexed)
    {
        json += R"(,{"buffer":0,"byteOffset":)" + std::to_string(positionsBytes + normalsBytes) +
                R"(,"byteLength":)" + std::to_string(indicesBytes) + "}";
    }
    json += R"(],"buffers":[{"byteLength":)" + std::to_string(bin.size()) + "}]}";
    return TestFiles::BinaryGltf(std::move(json), std::move(bin));
}

// Thirty-two closed cube meshes sharing material 0 (meeting MergeStaticPrimitivesByMaterial's
// threshold) where odd-indexed nodes carry negative scale [-1, 1, 1].
std::string StaticMergeMirroredNodesGlb()
{
    constexpr size_t kMeshCount = 32u;
    const CubeBufferData data = PackUnitCubeBuffers(true);
    const size_t positionsBytes = data.PositionsBin.size();
    const size_t normalsBytes = data.NormalsBin.size();
    const size_t indicesBytes = data.IndicesBin.size();
    std::string bin = data.PositionsBin + data.NormalsBin + data.IndicesBin;

    std::string sceneNodes;
    std::string nodesJson;
    std::string meshesJson;
    for (size_t index = 0; index < kMeshCount; ++index)
    {
        if (index > 0u)
        {
            sceneNodes += ',';
            nodesJson += ',';
            meshesJson += ',';
        }
        sceneNodes += std::to_string(index);
        const std::string translationX = std::to_string(index * 4u);
        if ((index % 2u) == 1u)
        {
            nodesJson += R"({"name":"Mirrored_)" + std::to_string(index) + R"(","mesh":)" + std::to_string(index) +
                         R"(,"translation":[)" + translationX + R"(,0,0],"scale":[-1,1,1]})";
        }
        else
        {
            nodesJson += R"({"name":"Unit_)" + std::to_string(index) + R"(","mesh":)" + std::to_string(index) +
                         R"(,"translation":[)" + translationX + R"(,0,0]})";
        }
        meshesJson += R"({"name":"Cube_)" + std::to_string(index) +
                      R"(","primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2,"material":0}]})";
    }

    const std::string json =
        std::string(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[)") + sceneNodes + R"(]}],"nodes":[)" +
        nodesJson + R"(],"materials":[{"name":"Shared"}],"meshes":[)" + meshesJson +
        R"(],"accessors":[{"bufferView":0,"componentType":5126,"count":24,"type":"VEC3","min":[-1,-1,-1],"max":[1,1,1]},)"
        R"({"bufferView":1,"componentType":5126,"count":24,"type":"VEC3"},)"
        R"({"bufferView":2,"componentType":5123,"count":36,"type":"SCALAR"}],)"
        R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":)" +
        std::to_string(positionsBytes) + R"(},{"buffer":0,"byteOffset":)" + std::to_string(positionsBytes) +
        R"(,"byteLength":)" + std::to_string(normalsBytes) + R"(},{"buffer":0,"byteOffset":)" +
        std::to_string(positionsBytes + normalsBytes) + R"(,"byteLength":)" + std::to_string(indicesBytes) +
        R"(}],"buffers":[{"byteLength":)" + std::to_string(bin.size()) + "}]}";
    return TestFiles::BinaryGltf(json, std::move(bin));
}

} // namespace

// Every imported triangle's index-order normal cross(p1 - p0, p2 - p0) agrees with its three
// corner vertex normals for both indexed and non-indexed primitives across mirroring options.
TEST(GltfImport, ImportedTriangleWindingMatchesVertexNormalsAcrossAxisOptions)
{
    constexpr float kFlatCubeMinCosine = 0.999f;
    struct AxisCase
    {
        const char* Label;
        bool MirrorX;
        bool MirrorY;
        bool MirrorZ;
        bool BakeRotation;
    };
    constexpr std::array<AxisCase, 5> kAxisCases = {{
        {"default MirrorX (reverseWinding true)", true, false, false, false},
        {"no mirror (reverseWinding false)", false, false, false, false},
        {"double mirror XY (reverseWinding false)", true, true, false, false},
        {"triple mirror XYZ (reverseWinding true)", true, true, true, false},
        {"default MirrorX with bake rotation", true, false, false, true},
    }};

    for (const bool indexed : {true, false})
    {
        const std::string glb = ClosedCubeGlb(indexed);
        const Vector<uint8> glbBytes = Bytes(glb);
        float mirroredVertex0X = 0.0f;
        float unmirroredVertex0X = 0.0f;

        for (const AxisCase& axisCase : kAxisCases)
        {
            FbxLoaderOptions options{};
            options.Axis.MirrorAxis[0] = axisCase.MirrorX;
            options.Axis.MirrorAxis[1] = axisCase.MirrorY;
            options.Axis.MirrorAxis[2] = axisCase.MirrorZ;
            if (axisCase.BakeRotation)
            {
                options.Axis.BakeRotationDeg[0] = 90.0f;
                options.Axis.BakeRotationAxisEnabled[0] = true;
                options.Axis.BakeRotationDeg[1] = 45.0f;
                options.Axis.BakeRotationAxisEnabled[1] = true;
            }

            ModelAsset asset(GUID::Generate(), indexed ? "cube_indexed.glb" : "cube_non_indexed.glb");
            ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, glbBytes, options)) << axisCase.Label;
            ASSERT_EQ(asset.GetMeshCount(), 1u) << axisCase.Label;
            const Mesh& mesh = asset.GetMesh(0);
            ASSERT_EQ(mesh.Indices.size(), 36u) << axisCase.Label;

            const std::string traceLabel =
                std::string(indexed ? "indexed: " : "non-indexed: ") + axisCase.Label;
            const TestUtils::MeshWindingSummary summary =
                TestUtils::ExpectTrianglesFaceVertexNormals(mesh, traceLabel);
            TestUtils::ExpectTrianglesFaceOutwardFromOrigin(mesh, traceLabel);
            EXPECT_EQ(summary.TriangleCount, 12u) << traceLabel;
            EXPECT_EQ(summary.DegenerateTriangles, 0u) << traceLabel;
            EXPECT_GT(summary.MinimumCornerCosine, kFlatCubeMinCosine) << traceLabel;

            if (axisCase.MirrorX && !axisCase.MirrorY && !axisCase.MirrorZ && !axisCase.BakeRotation)
                mirroredVertex0X = mesh.Vertices[0].Position[0];
            if (!axisCase.MirrorX && !axisCase.MirrorY && !axisCase.MirrorZ && !axisCase.BakeRotation)
                unmirroredVertex0X = mesh.Vertices[0].Position[0];
        }

        EXPECT_NEAR(mirroredVertex0X, -unmirroredVertex0X, 1.0e-5f);
        EXPECT_GT(std::fabs(unmirroredVertex0X), 0.5f);
    }
}

// Merging static primitives that include a negatively scaled node keeps triangle winding aligned
// with transformed vertex normals.
TEST(GltfImport, StaticMergeWithMirroredNodeKeepsTriangleWindingAlignedWithNormals)
{
    constexpr float kFlatCubeMinCosine = 0.999f;
    constexpr size_t kExpectedMergedTriangles = 32u * 12u;
    const Vector<uint8> glbBytes = Bytes(StaticMergeMirroredNodesGlb());

    for (const bool mirrorX : {true, false})
    {
        FbxLoaderOptions options{};
        options.Axis.MirrorAxis[0] = mirrorX;
        ModelAsset asset(GUID::Generate(), "merged_mirrored.glb");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, glbBytes, options));
        ASSERT_EQ(asset.GetMeshCount(), 1u);
        const Mesh& mesh = asset.GetMesh(0);
        ASSERT_EQ(mesh.Indices.size(), kExpectedMergedTriangles * 3u);
        const TestUtils::MeshWindingSummary summary = TestUtils::ExpectTrianglesFaceVertexNormals(
            mesh, mirrorX ? "merged mirrored nodes (MirrorX on)" : "merged mirrored nodes (MirrorX off)");
        EXPECT_EQ(summary.TriangleCount, kExpectedMergedTriangles);
        EXPECT_EQ(summary.DegenerateTriangles, 0u);
        EXPECT_GT(summary.MinimumCornerCosine, kFlatCubeMinCosine);
    }
}

// The committed Khronos Lantern primitive carries authored normals; every imported triangle must
// face its vertex normals with both mirroring on and mirroring off.
TEST(GltfImport, LanternFixtureTriangleWindingMatchesAuthoredNormals)
{
    const std::filesystem::path fixture =
        GameEngine::TestPaths::StagedRoot() / "Engine/Tests/Fixtures/lantern_body_tangents.gltf";
    std::ifstream input(fixture, std::ios::binary);
    ASSERT_TRUE(input.is_open()) << fixture;
    const std::string json((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const Vector<uint8> gltfBytes = Bytes(json);

    for (const bool mirrorX : {true, false})
    {
        FbxLoaderOptions options{};
        options.Axis.MirrorAxis[0] = mirrorX;
        ModelAsset asset(GUID::Generate(), fixture);
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, gltfBytes, options));
        ASSERT_EQ(asset.GetMeshCount(), 1u);
        TestUtils::ExpectTrianglesFaceVertexNormals(
            asset.GetMesh(0), mirrorX ? "lantern fixture (MirrorX on)" : "lantern fixture (MirrorX off)");
    }
}

namespace
{

// The material document the one material of `materialJson` converts to.
MaterialDocument ImportOnlyDocument(std::string_view materialJson)
{
    return Engine::Renderer::ModelMaterialBridge::Convert(GUID::Generate(), 0, ImportOnlyMaterial(materialJson))
        .document;
}

std::optional<float> FloatProperty(const MaterialDocument& doc, const std::string& name)
{
    const auto it = doc.properties.find(name);
    if (it == doc.properties.end() || !std::holds_alternative<float>(it->second))
        return std::nullopt;
    return std::get<float>(it->second);
}

std::optional<bool> BoolProperty(const MaterialDocument& doc, const std::string& name)
{
    const auto it = doc.properties.find(name);
    if (it == doc.properties.end() || !std::holds_alternative<bool>(it->second))
        return std::nullopt;
    return std::get<bool>(it->second);
}

std::vector<float> VectorProperty(const MaterialDocument& doc, const std::string& name)
{
    const auto it = doc.properties.find(name);
    if (it == doc.properties.end() || !std::holds_alternative<std::vector<float>>(it->second))
        return {};
    return std::get<std::vector<float>>(it->second);
}

void ExpectFloatProperty(const MaterialDocument& doc, const std::string& name, float expected)
{
    const std::optional<float> value = FloatProperty(doc, name);
    ASSERT_TRUE(value.has_value()) << name;
    EXPECT_FLOAT_EQ(*value, expected) << name;
}

void ExpectVectorProperty(const MaterialDocument& doc, const std::string& name, std::vector<float> expected)
{
    const std::vector<float> value = VectorProperty(doc, name);
    ASSERT_EQ(value.size(), expected.size()) << name;
    for (size_t i = 0; i < expected.size(); ++i)
        EXPECT_FLOAT_EQ(value[i], expected[i]) << name << "[" << i << "]";
}

// The properties that only a glTF material extension writes.
constexpr std::array<std::string_view, 26> kExtensionProperties = {
    "enableClearCoat", "clearCoat", "clearCoatRoughness", "enableCoatNormal",
    "enableSheen", "sheenColor", "sheenRoughness",
    "enableTransmission", "transmissionWeight", "transmissionColor",
    "enableTransmissionThick", "refractionDistance", "attenuationColor", "attenuationDistance",
    "specularIor", "specularWeight", "specularColor",
    "enableAnisotropy", "anisotropy", "anisotropyRotation",
    "enableIridescence", "thinFilmWeight", "thinFilmIor", "thinFilmThickness",
    "clearCoatIor", "diffuseRoughness",
};

// The eight material extensions the importer reads.
constexpr std::string_view kReadMaterialExtensions =
    R"("KHR_materials_clearcoat", "KHR_materials_sheen", "KHR_materials_transmission", "KHR_materials_volume",
       "KHR_materials_ior", "KHR_materials_specular", "KHR_materials_anisotropy", "KHR_materials_iridescence")";

} // namespace

TEST(GltfImport, ClearcoatImportsAsTheCoatLobe)
{
    const MaterialDocument doc = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_clearcoat": {"clearcoatFactor": 0.7, "clearcoatRoughnessFactor": 0.2}}})");
    EXPECT_EQ(BoolProperty(doc, "enableClearCoat"), std::optional<bool>(true));
    ExpectFloatProperty(doc, "clearCoat", 0.7f);
    ExpectFloatProperty(doc, "clearCoatRoughness", 0.2f);
}

// An extension that sets nothing takes the specification's defaults, not the engine's, and a
// lobe whose strength is 0 is not compiled in.
TEST(GltfImport, ClearcoatWithoutFactorsTakesTheSpecificationDefaults)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_clearcoat": {}}})");
    EXPECT_EQ(BoolProperty(doc, "enableClearCoat"), std::optional<bool>(false));
    ExpectFloatProperty(doc, "clearCoat", 0.0f);
    ExpectFloatProperty(doc, "clearCoatRoughness", 0.0f);
}

// The sheen lobe reads its roughness as alpha (standard_pbr.glsl, GE_CharlieLobe); glTF gives
// the perceptual roughness, whose square is alpha.
TEST(GltfImport, SheenImportsWithItsRoughnessSquared)
{
    const MaterialDocument doc = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_sheen": {"sheenColorFactor": [0.2, 0.4, 0.6], "sheenRoughnessFactor": 0.5}}})");
    EXPECT_EQ(BoolProperty(doc, "enableSheen"), std::optional<bool>(true));
    ExpectVectorProperty(doc, "sheenColor", {0.2f, 0.4f, 0.6f});
    ExpectFloatProperty(doc, "sheenRoughness", 0.25f);
}

TEST(GltfImport, SheenWithoutFactorsTakesTheSpecificationDefaults)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_sheen": {}}})");
    EXPECT_EQ(BoolProperty(doc, "enableSheen"), std::optional<bool>(false));
    ExpectVectorProperty(doc, "sheenColor", {0.0f, 0.0f, 0.0f});
    ExpectFloatProperty(doc, "sheenRoughness", 0.0f);
}

// glTF tints the transmitted light with the base color; the engine's glass tints it with
// transmissionColor. The volume's thickness is the thick path's length.
TEST(GltfImport, TransmissionAndVolumeImportAsThickGlass)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({
        "pbrMetallicRoughness": {"baseColorFactor": [0.9, 0.8, 0.7, 1.0]},
        "extensions": {"KHR_materials_transmission": {"transmissionFactor": 0.8},
                       "KHR_materials_volume": {"thicknessFactor": 0.5, "attenuationColor": [0.5, 0.6, 0.7],
                                                "attenuationDistance": 2.0}}})");
    EXPECT_EQ(BoolProperty(doc, "enableTransmission"), std::optional<bool>(true));
    ExpectFloatProperty(doc, "transmissionWeight", 0.8f);
    ExpectVectorProperty(doc, "transmissionColor", {0.9f, 0.8f, 0.7f});
    EXPECT_EQ(BoolProperty(doc, "enableTransmissionThick"), std::optional<bool>(true));
    ExpectFloatProperty(doc, "refractionDistance", 0.5f);
    ExpectVectorProperty(doc, "attenuationColor", {0.5f, 0.6f, 0.7f});
    ExpectFloatProperty(doc, "attenuationDistance", 2.0f);
}

// Without a volume the glass is thin-walled; an attenuation distance the file leaves out is
// infinite, which the engine writes as 0 (no absorption).
TEST(GltfImport, TransmissionWithoutAVolumeIsThinAndAVolumeWithoutADistanceAbsorbsNothing)
{
    const MaterialDocument thin = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_transmission": {"transmissionFactor": 1.0}}})");
    EXPECT_EQ(BoolProperty(thin, "enableTransmission"), std::optional<bool>(true));
    EXPECT_EQ(BoolProperty(thin, "enableTransmissionThick"), std::optional<bool>(false));

    const MaterialDocument thick = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_transmission": {"transmissionFactor": 1.0},
                           "KHR_materials_volume": {"thicknessFactor": 1.5}}})");
    EXPECT_EQ(BoolProperty(thick, "enableTransmissionThick"), std::optional<bool>(true));
    ExpectFloatProperty(thick, "attenuationDistance", 0.0f);
    ExpectVectorProperty(thick, "attenuationColor", {1.0f, 1.0f, 1.0f});
}

TEST(GltfImport, IorImportsAsTheSpecularIor)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_ior": {"ior": 1.33}}})");
    ExpectFloatProperty(doc, "specularIor", 1.33f);
}

// KHR_materials_ior 0 is an infinite index: the dielectric F0 is the specular color, not 0.
TEST(GltfImport, IorZeroImportsAsAMirrorFresnel)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_ior": {"ior": 0}}})");
    const std::optional<float> ior = FloatProperty(doc, "specularIor");
    ASSERT_TRUE(ior.has_value());
    // As GE_DielectricF0Scalar reads it: an index under 1 is taken as 1.
    const float shaded = std::max(*ior, 1.0f);
    const float reflectance = (shaded - 1.0f) / (shaded + 1.0f);
    EXPECT_GT(reflectance * reflectance, 0.999f) << *ior;
}

// An imported material with a lobe gives the export a set that the cook makes programs for; one without
// a lobe draws with the stand-in of its alpha mode.
TEST(GltfImport, AnImportedSheenMaterialGivesTheCookASet)
{
    const std::vector<MaterialDocument> documents = {
        ImportOnlyDocument(R"({"extensions": {"KHR_materials_sheen": {"sheenColorFactor": [1, 1, 1]}}})"),
        ImportOnlyDocument(R"({"name": "Plain"})")};
    EXPECT_EQ(ImportedMeshMaterialName(documents[1]), ImportedMeshMaterialName(documents[1].alphaMode));
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
                                         ("gltf_material_sets_" + std::string(GUID::Generate().ToString().c_str()));
    std::string error;
    ASSERT_EQ(WriteImportedMaterialTargets(folder, documents, error), folder) << error;
    std::vector<std::string> names;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
        names.push_back(PathToUtf8(entry.path().filename()));
    std::error_code removeError;
    std::filesystem::remove_all(folder, removeError);
    EXPECT_EQ(names, std::vector<std::string>{ImportedMeshMaterialName(documents[0]) + ".material"});
}

TEST(GltfImport, SpecularImportsAsTheSpecularWeightAndColor)
{
    const MaterialDocument doc = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_specular": {"specularFactor": 0.5, "specularColorFactor": [1.0, 0.5, 0.25]}}})");
    ExpectFloatProperty(doc, "specularWeight", 0.5f);
    ExpectVectorProperty(doc, "specularColor", {1.0f, 0.5f, 0.25f});
}

TEST(GltfImport, AnisotropyImportsItsStrengthAndRotation)
{
    const MaterialDocument doc = ImportOnlyDocument(
        R"({"extensions": {"KHR_materials_anisotropy": {"anisotropyStrength": 0.6, "anisotropyRotation": 0.5}}})");
    EXPECT_EQ(BoolProperty(doc, "enableAnisotropy"), std::optional<bool>(true));
    ExpectFloatProperty(doc, "anisotropy", 0.6f);
    ExpectFloatProperty(doc, "anisotropyRotation", 0.5f);
}

// Without a thickness texture glTF's film is iridescenceThicknessMaximum thick.
TEST(GltfImport, IridescenceImportsAsTheThinFilm)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_iridescence":
        {"iridescenceFactor": 0.9, "iridescenceIor": 1.4, "iridescenceThicknessMaximum": 500.0}}})");
    EXPECT_EQ(BoolProperty(doc, "enableIridescence"), std::optional<bool>(true));
    ExpectFloatProperty(doc, "thinFilmWeight", 0.9f);
    ExpectFloatProperty(doc, "thinFilmIor", 1.4f);
    ExpectFloatProperty(doc, "thinFilmThickness", 500.0f);

    const MaterialDocument defaults =
        ImportOnlyDocument(R"({"extensions": {"KHR_materials_iridescence": {"iridescenceFactor": 1.0}}})");
    ExpectFloatProperty(defaults, "thinFilmIor", 1.3f);
    ExpectFloatProperty(defaults, "thinFilmThickness", 400.0f);
}

TEST(GltfImport, ClearcoatNormalTextureImportsAsTheCoatNormalMap)
{
    const MaterialDocument doc = ImportOnlyDocument(R"({"extensions": {"KHR_materials_clearcoat":
        {"clearcoatFactor": 1.0, "clearcoatNormalTexture": {"index": 0}}}})");
    EXPECT_EQ(BoolProperty(doc, "enableCoatNormal"), std::optional<bool>(true));
    const auto map = doc.textures.find("coatNormalMap");
    ASSERT_NE(map, doc.textures.end());
    EXPECT_EQ(map->second, "__embedded:0");
}

// The textures of read extensions that have no slot in the engine's material are named in one line for the
// model, with their materials.
TEST(GltfImport, AnExtensionTextureWithoutASlotIsReported)
{
    ModelAsset asset(GUID::Generate(), "sheen_texture.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(
            asset,
            Bytes(TriangleWithMaterial(R"({"name": "Velvet", "extensions": {"KHR_materials_sheen":
                {"sheenColorFactor": [1, 1, 1], "sheenColorTexture": {"index": 0}}}},
                {"name": "Satin", "extensions": {"KHR_materials_sheen": {"sheenColorTexture": {"index": 0}}}})")),
            FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sheenColorTexture"), 1u);
    const std::string line = TestLog::FirstLineContaining(lines, "sheenColorTexture");
    EXPECT_NE(line.find("Velvet"), std::string::npos) << line;
    EXPECT_NE(line.find("Satin"), std::string::npos) << line;
}

// A file that requires the read material extensions loads.
TEST(GltfImport, RequiredMaterialExtensionsLoad)
{
    const std::string json = ReplacePlaceholder(
        TriangleWithMaterial(R"({"extensions": {"KHR_materials_clearcoat": {"clearcoatFactor": 1.0}}})"),
        R"("extensionsUsed": ["KHR_materials_emissive_strength"],)",
        std::string(R"("extensionsUsed": [)") + std::string(kReadMaterialExtensions) +
            R"(], "extensionsRequired": [)" + std::string(kReadMaterialExtensions) + "],");
    ModelAsset asset(GUID::Generate(), "requires_material_extensions.gltf");
    EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
}

// The derived record keeps every extension, so the shader warm-up that reads it compiles the
// variants the imported material uses.
TEST(GltfImport, TheDerivedMaterialRecordKeepsTheExtensions)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"extensions": {
        "KHR_materials_clearcoat": {"clearcoatFactor": 0.5, "clearcoatNormalTexture": {"index": 0}},
        "KHR_materials_sheen": {"sheenColorFactor": [0.1, 0.2, 0.3]},
        "KHR_materials_transmission": {"transmissionFactor": 0.4},
        "KHR_materials_volume": {"thicknessFactor": 0.2},
        "KHR_materials_ior": {"ior": 1.2},
        "KHR_materials_specular": {"specularFactor": 0.7},
        "KHR_materials_anisotropy": {"anisotropyStrength": 0.3},
        "KHR_materials_iridescence": {"iridescenceFactor": 0.6}}})");
    const std::filesystem::path file = std::filesystem::temp_directory_path() /
                                       ("gltf_material_record_" + std::string(GUID::Generate().ToString().c_str()) + ".json");
    ASSERT_EQ(WriteImportedMaterialCache(file, {material}), ImportedMaterialCacheWrite::Written);
    const std::optional<Vector<ImportedMaterialData>> read = ReadImportedMaterialCache(file);
    std::error_code removeError;
    std::filesystem::remove(file, removeError);
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(read->size(), 1u);
    const auto convert = [](const ImportedMaterialData& data) {
        return SerializeMaterialDocument(Engine::Renderer::ModelMaterialBridge::Convert(GUID::Null(), 0, data).document)
            .dump(2);
    };
    EXPECT_EQ(convert((*read)[0]), convert(material));
}

namespace
{
// A version 4 derived material record of one material, "Old", with `extensions` after its last key.
std::optional<Vector<ImportedMaterialData>> ReadDerivedRecord(const std::string& extensions)
{
    const std::string transform = "[1, 1, 0, 0, 1, 1, 0, 0]";
    const std::string record = R"({"version": 4, "materials": [{"name": "Old", "diffuseTexture": "",
        "normalTexture": "", "specularTexture": "", "emissiveTexture": "", "occlusionTexture": "",
        "roughnessTexture": "", "metallicTexture": "", "diffuseTextureTransform": )" + transform +
        R"(, "normalTextureTransform": )" + transform + R"(, "specularTextureTransform": )" + transform +
        R"(, "emissiveTextureTransform": )" + transform + R"(, "occlusionTextureTransform": )" + transform +
        R"(, "roughnessTextureTransform": )" + transform + R"(, "metallicTextureTransform": )" + transform +
        R"(, "diffuseColor": [1, 0, 0, 1], "specularColor": [1, 1, 1], "emissiveColor": [0, 0, 0],
        "shininess": 0, "metallic": 0, "roughness": 0.5, "doubleSided": false, "alphaMode": 0,
        "alphaCutoff": 0.5, "alphaModeInferred": false, "ignoresVertexColor": false)" + extensions + "}]}";
    const std::filesystem::path file = std::filesystem::temp_directory_path() /
                                       ("gltf_old_record_" + std::string(GUID::Generate().ToString().c_str()) + ".json");
    {
        std::ofstream out(file, std::ios::binary);
        out << record;
    }
    std::optional<Vector<ImportedMaterialData>> read = ReadImportedMaterialCache(file);
    std::error_code removeError;
    std::filesystem::remove(file, removeError);
    return read;
}

void ExpectColor(const Mathematics::Vector3& actual, const Mathematics::Vector3& expected)
{
    EXPECT_FLOAT_EQ(actual.x, expected.x);
    EXPECT_FLOAT_EQ(actual.y, expected.y);
    EXPECT_FLOAT_EQ(actual.z, expected.z);
}
} // namespace

// A record written before the extensions were kept has no "extensions" key and still reads.
TEST(GltfImport, ADerivedMaterialRecordWithoutExtensionsReads)
{
    const std::optional<Vector<ImportedMaterialData>> read = ReadDerivedRecord("");
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(read->size(), 1u);
    EXPECT_EQ(std::string((*read)[0].Name.c_str()), "Old");
    EXPECT_FALSE((*read)[0].ClearCoat.has_value());
    EXPECT_FALSE((*read)[0].Volume.has_value());
    EXPECT_TRUE((*read)[0].CoatNormalTexture.empty());
}

// The record names each extension value; a value it does not hold takes the specification's default.
TEST(GltfImport, ADerivedMaterialRecordReadsNamedExtensionValues)
{
    const std::optional<Vector<ImportedMaterialData>> read = ReadDerivedRecord(R"(, "extensions": {
        "volume": {"thickness": 0.2}, "sheen": {"roughness": 0.4}, "iridescence": {"factor": 0.6},
        "specular": {"color": [1, 0.5, 0.25]}})");
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(read->size(), 1u);
    const ImportedMaterialData& material = (*read)[0];
    ASSERT_TRUE(material.Volume && material.Sheen && material.Iridescence && material.Specular);
    EXPECT_FLOAT_EQ(material.Volume->Thickness, 0.2f);
    ExpectColor(material.Volume->AttenuationColor, {1.0f, 1.0f, 1.0f});
    EXPECT_TRUE(std::isinf(material.Volume->AttenuationDistance));
    EXPECT_FLOAT_EQ(material.Sheen->Roughness, 0.4f);
    ExpectColor(material.Sheen->Color, {0.0f, 0.0f, 0.0f});
    EXPECT_FLOAT_EQ(material.Iridescence->Factor, 0.6f);
    EXPECT_FLOAT_EQ(material.Iridescence->Ior, 1.3f);
    EXPECT_FLOAT_EQ(material.Iridescence->ThicknessMax, 400.0f);
    EXPECT_FLOAT_EQ(material.Specular->Factor, 1.0f);
    ExpectColor(material.Specular->Color, {1.0f, 0.5f, 0.25f});
    EXPECT_FALSE(material.ClearCoat.has_value());
}

namespace
{
constexpr std::array<float, 8> kIdentityUvTransform = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};

// The document the bridge derives from `material`.
MaterialDocument DerivedDocument(const ImportedMaterialData& material)
{
    return Engine::Renderer::ModelMaterialBridge::Convert(GUID::Null(), 0, material).document;
}

void ExpectUvTransform(const std::array<float, 8>& actual, const std::array<float, 8>& expected)
{
    for (size_t i = 0; i < expected.size(); ++i)
        EXPECT_NEAR(actual[i], expected[i], 1e-6f) << "element " << i;
}

// The transform of `texture` in `doc`; identity when the document carries none.
std::array<float, 8> DocumentUvTransform(const MaterialDocument& doc, const std::string& texture)
{
    const auto it = doc.textureTransforms.find(texture);
    return it == doc.textureTransforms.end() ? kIdentityUvTransform : it->second;
}
} // namespace

// A brick wall tiled 8 times on every map: each slot of the material holds the tiling, and the
// derived material carries it on each of its textures.
TEST(GltfImport, ATextureTransformOnEverySlotImportsOnEachSlot)
{
    const std::string tiled = R"("extensions": {"KHR_texture_transform": {"scale": [8, 8]}})";
    const ImportedMaterialData material = ImportOnlyMaterial(
        R"({"name": "Bricks", "pbrMetallicRoughness": {"baseColorTexture": {"index": 0, )" + tiled +
        R"(}, "metallicRoughnessTexture": {"index": 0, )" + tiled + R"(}}, "normalTexture": {"index": 0, )" + tiled +
        R"(}, "emissiveTexture": {"index": 0, )" + tiled + R"(}, "occlusionTexture": {"index": 0, )" + tiled + "}}");
    const std::array<float, 8> scale8 = {8.0f, 0.0f, 0.0f, 0.0f, 0.0f, 8.0f, 0.0f, 0.0f};
    EXPECT_EQ(material.DiffuseTextureTransform, scale8);
    EXPECT_EQ(material.NormalTextureTransform, scale8);
    EXPECT_EQ(material.SpecularTextureTransform, scale8);
    EXPECT_EQ(material.EmissiveTextureTransform, scale8);
    EXPECT_EQ(material.OcclusionTextureTransform, scale8);
    const MaterialDocument doc = DerivedDocument(material);
    for (const char* texture : {"albedoMap", "normalMap", "metallicRoughnessMap", "emissiveMap", "aoMap"})
        EXPECT_EQ(DocumentUvTransform(doc, texture), scale8) << texture;
}

// Each slot keeps its own transform; an offset alone leaves the scale at 1.
TEST(GltfImport, DifferentTextureTransformsImportPerSlot)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"name": "Mixed",
        "pbrMetallicRoughness": {"baseColorTexture": {"index": 0,
            "extensions": {"KHR_texture_transform": {"scale": [2, 2], "offset": [0.5, 0]}}}},
        "normalTexture": {"index": 0, "extensions": {"KHR_texture_transform": {"scale": [4, 4]}}},
        "occlusionTexture": {"index": 0, "extensions": {"KHR_texture_transform": {"offset": [0.25, 0.75]}}}})");
    EXPECT_EQ(material.DiffuseTextureTransform, (std::array<float, 8>{2.0f, 0.0f, 0.5f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f}));
    EXPECT_EQ(material.NormalTextureTransform, (std::array<float, 8>{4.0f, 0.0f, 0.0f, 0.0f, 0.0f, 4.0f, 0.0f, 0.0f}));
    EXPECT_EQ(material.OcclusionTextureTransform,
              (std::array<float, 8>{1.0f, 0.0f, 0.25f, 0.0f, 0.0f, 1.0f, 0.75f, 0.0f}));
    EXPECT_EQ(material.SpecularTextureTransform, kIdentityUvTransform);
    EXPECT_EQ(material.EmissiveTextureTransform, kIdentityUvTransform);
}

// glTF composes offset * rotation * scale with the UV origin at the top left: a quarter turn with
// scale (2, 3) gives u' = 3 v + 0.25 and v' = -2 u + 0.5.
TEST(GltfImport, ARotatedTextureTransformImportsAsItsMatrix)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"name": "Turned",
        "pbrMetallicRoughness": {"baseColorTexture": {"index": 0, "extensions": {"KHR_texture_transform":
            {"rotation": 1.5707963, "scale": [2, 3], "offset": [0.25, 0.5]}}}}})");
    ExpectUvTransform(material.DiffuseTextureTransform, {0.0f, 3.0f, 0.25f, 0.0f, -2.0f, 0.0f, 0.5f, 0.0f});
    ExpectUvTransform(DocumentUvTransform(DerivedDocument(material), "albedoMap"),
                      {0.0f, 3.0f, 0.25f, 0.0f, -2.0f, 0.0f, 0.5f, 0.0f});
}

// An alpha-tested leaf in one cell of an atlas. The depth prepass and the shadow cascades cut it out
// with the albedo's opacity sampled through the albedo slot's rows (standard_pbr.glsl), so the cell
// must reach the derived material on albedoMap together with the Mask mode.
TEST(GltfImport, AnAlphaTestedLeafInAnAtlasCellCarriesTheCellToItsAlbedo)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"name": "Leaf", "alphaMode": "MASK",
        "pbrMetallicRoughness": {"baseColorTexture": {"index": 0, "extensions": {"KHR_texture_transform":
            {"scale": [0.25, 0.25], "offset": [0.5, 0.25]}}}}})");
    const std::array<float, 8> cell = {0.25f, 0.0f, 0.5f, 0.0f, 0.0f, 0.25f, 0.25f, 0.0f};
    EXPECT_EQ(material.DiffuseTextureTransform, cell);
    const MaterialDocument doc = DerivedDocument(material);
    EXPECT_EQ(doc.alphaMode, MaterialAlphaMode::Mask);
    EXPECT_EQ(DocumentUvTransform(doc, "albedoMap"), cell);
}

// A material without the extension imports every transform as the identity, absent slots included,
// and derives a document without a transform.
TEST(GltfImport, AMaterialWithoutTheTextureTransformImportsIdentityTransforms)
{
    const ImportedMaterialData material = ImportOnlyMaterial(
        R"({"name": "Plain", "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}},
            "extensions": {"KHR_materials_clearcoat": {"clearcoatFactor": 1, "clearcoatNormalTexture": {"index": 0}}}})");
    for (const std::array<float, 8>* transform :
         {&material.DiffuseTextureTransform, &material.NormalTextureTransform, &material.SpecularTextureTransform,
          &material.EmissiveTextureTransform, &material.OcclusionTextureTransform, &material.RoughnessTextureTransform,
          &material.MetallicTextureTransform, &material.CoatNormalTextureTransform})
        EXPECT_EQ(std::memcmp(transform->data(), kIdentityUvTransform.data(), sizeof(kIdentityUvTransform)), 0);
    EXPECT_TRUE(DerivedDocument(material).textureTransforms.empty());
}

// The clear coat normal map keeps its tiling through the derived material record.
TEST(GltfImport, AClearCoatNormalTransformImportsAndTheRecordKeepsIt)
{
    const ImportedMaterialData material = ImportOnlyMaterial(R"({"name": "Paint", "extensions": {
        "KHR_materials_clearcoat": {"clearcoatFactor": 1, "clearcoatNormalTexture": {"index": 0,
            "extensions": {"KHR_texture_transform": {"scale": [3, 3]}}}}}})");
    const std::array<float, 8> scale3 = {3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 3.0f, 0.0f, 0.0f};
    EXPECT_EQ(material.CoatNormalTextureTransform, scale3);
    EXPECT_EQ(DocumentUvTransform(DerivedDocument(material), "coatNormalMap"), scale3);

    const std::filesystem::path file = std::filesystem::temp_directory_path() /
                                       ("gltf_coat_transform_" + std::string(GUID::Generate().ToString().c_str()) + ".json");
    ASSERT_EQ(WriteImportedMaterialCache(file, {material}), ImportedMaterialCacheWrite::Written);
    const std::optional<Vector<ImportedMaterialData>> read = ReadImportedMaterialCache(file);
    std::error_code removeError;
    std::filesystem::remove(file, removeError);
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(read->size(), 1u);
    EXPECT_EQ((*read)[0].CoatNormalTextureTransform, scale3);
}

// A file that requires KHR_texture_transform loads, and the import does not list it as ignored.
TEST(GltfImport, RequiredTextureTransformLoadsAndIsNotListedAsIgnored)
{
    const std::string json = ReplacePlaceholder(
        TriangleWithMaterial(R"({"pbrMetallicRoughness": {"baseColorTexture": {"index": 0,
            "extensions": {"KHR_texture_transform": {"scale": [2, 2]}}}}})"),
        R"("extensionsUsed": ["KHR_materials_emissive_strength"])",
        R"("extensionsUsed": ["KHR_texture_transform"], "extensionsRequired": ["KHR_texture_transform"])");
    ModelAsset asset(GUID::Generate(), "required_texture_transform.gltf");
    std::vector<std::string> lines;
    bool loaded = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("GltfImportTests sink is live");
        loaded = ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{});
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_TRUE(loaded);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "KHR_texture_transform"), 0u);
}

// A texture on another UV set, with a transform's texCoord or the view's own, is sampled on TEXCOORD_0,
// the only set the loader reads; one warning for the model names each material and texture.
TEST(GltfImport, ATextureOnAnotherUvSetIsReportedOnce)
{
    ModelAsset asset(GUID::Generate(), "uv_set_transform.gltf");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("GltfImportTests sink is live");
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(
            asset,
            Bytes(TriangleWithMaterial(R"({"name": "Decal", "pbrMetallicRoughness": {"baseColorTexture": {"index": 0,
                "extensions": {"KHR_texture_transform": {"scale": [2, 2], "texCoord": 1}}}}},
                {"name": "Trim", "normalTexture": {"index": 0, "texCoord": 1,
                "extensions": {"KHR_texture_transform": {"offset": [0.5, 0]}}}},
                {"name": "Baked", "occlusionTexture": {"index": 0, "texCoord": 1}})")),
            FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "UV set this engine does not read"), 1u);
    const std::string line = TestLog::FirstLineContaining(lines, "UV set this engine does not read");
    EXPECT_NE(line.find("uv_set_transform.gltf"), std::string::npos) << line;
    EXPECT_NE(line.find("'Decal' (baseColorTexture (TEXCOORD_1))"), std::string::npos) << line;
    EXPECT_NE(line.find("'Trim' (normalTexture (TEXCOORD_1))"), std::string::npos) << line;
    EXPECT_NE(line.find("'Baked' (occlusionTexture (TEXCOORD_1))"), std::string::npos) << line;
    ASSERT_EQ(asset.GetMaterials().size(), 3u);
    EXPECT_EQ(asset.GetMaterials()[0].DiffuseTextureTransform[0], 2.0f);
}

// A material without an extension converts to a document with no property an extension writes,
// and keeps the bytes it had before the extensions were read (each fixture's hash is recorded in
// the result file for a comparison across builds).
TEST(GltfImport, MaterialsWithoutExtensionsWriteNoExtensionProperty)
{
    const std::filesystem::path fixtures = GameEngine::TestPaths::StagedRoot() / "Engine/Tests/Fixtures";
    const std::array<std::filesystem::path, 6> files = {
        fixtures / "authored_lod_cube.gltf",       fixtures / "lantern_body_tangents.gltf",
        fixtures / "msft_lod_cube.gltf",           fixtures / "msft_lod_cube_dualtag.gltf",
        fixtures / "msft_lod_cube_nocoverage.gltf", fixtures / "HandleFrameBench/Assets/Models/Fox/Fox.glb",
    };
    size_t documents = 0;
    for (const std::filesystem::path& file : files)
    {
        std::ifstream input(file, std::ios::binary);
        ASSERT_TRUE(input.is_open()) << file;
        const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        ModelAsset asset(GUID::Generate(), file.filename());
        ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(bytes), FbxLoaderOptions{})) << file;
        std::string serialized;
        for (uint32_t i = 0; i < asset.GetMaterials().size(); ++i)
        {
            const MaterialDocument doc = Engine::Renderer::ModelMaterialBridge::Convert(
                GUID::Null(), i, asset.GetMaterials()[i]).document;
            for (const std::string_view name : kExtensionProperties)
                EXPECT_FALSE(doc.properties.contains(std::string(name))) << file << " " << name;
            serialized += SerializeMaterialDocument(doc).dump(2);
            ++documents;
        }
        ::testing::Test::RecordProperty(file.filename().string(), std::to_string(Hashing::Fnv1a64(serialized)));
    }
    EXPECT_GT(documents, 0u);
}

namespace
{

// The FBX form of MorphWeightClip.gltf, in centimeters: the quad "Blob" with the blend channel "Bulge" (its two top
// vertices move 50 cm along +Y), keyed 0, 100, 0 percent at 0, 0.5 and 1 s.
constexpr std::string_view kPulseFbx = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
Objects:  {
	Geometry: 4000, "Geometry::BlobQuad", "Mesh" {
		Vertices: *12 { a: -50,0,0,50,0,0,50,100,0,-50,100,0 }
		PolygonVertexIndex: *4 { a: 0,1,2,-4 }
		GeometryVersion: 124
	}
	Model: 4001, "Model::Blob", "Mesh" {
		Version: 232
	}
	Geometry: 4002, "Geometry::Bulge", "Shape" {
		Version: 100
		Indexes: *2 { a: 2,3 }
		Vertices: *6 { a: 0,50,0,0,50,0 }
	}
	Deformer: 4003, "Deformer::Morpher", "BlendShape" {
		Version: 100
	}
	Deformer: 4004, "SubDeformer::Bulge", "BlendShapeChannel" {
		Version: 100
		DeformPercent: 0
		FullWeights: *1 { a: 100 }
		Properties70:  {
			P: "DeformPercent", "Number", "", "A",0
		}
	}
	AnimationStack: 3100, "AnimStack::Pulse", "" {
		Properties70:  {
			P: "LocalStop", "KTime", "Time", "",46186158000
			P: "ReferenceStop", "KTime", "Time", "",46186158000
		}
	}
	AnimationLayer: 3101, "AnimLayer::Pulse", "" {
	}
	AnimationCurveNode: 3108, "AnimCurveNode::DeformPercent", "" {
		Properties70:  {
			P: "d|DeformPercent", "Number", "", "A",0
		}
	}
	AnimationCurve: 3109, "AnimCurve::", "" {
		Default: 0
		KeyVer: 4000
		KeyTime: *3 { a: 0,23093079000,46186158000 }
		KeyValueFloat: *3 { a: 0,100,0 }
		KeyAttrFlags: *1 { a: 24840 }
		KeyAttrDataFloat: *4 { a: 0,0,0,0 }
		KeyAttrRefCount: *1 { a: 3 }
	}
}
Connections:  {
	C: "OO",4001,0
	C: "OO",4000,4001
	C: "OO",4003,4000
	C: "OO",4004,4003
	C: "OO",4002,4004
	C: "OO",3101,3100
	C: "OO",3108,3101
	C: "OP",3108,4004, "DeformPercent"
	C: "OP",3109,3108, "d|DeformPercent"
}
)";

// The channel of `clip` that drives target `targetName` of the first mesh of `model`, bound as AnimationSystem binds
// it; null if none.
const AnimChannel* MorphChannelOf(const AnimationClip& clip, const ModelAsset& model, std::string_view targetName)
{
    const Mesh& mesh = model.GetMesh(0);
    for (const auto& target : Engine::Renderer::BindClipMorphTargets(model, 0, clip).Targets)
    {
        if (mesh.MorphTargets[target.Weight].Name == targetName)
            return &clip.GetChannels()[target.Channel];
    }
    return nullptr;
}

} // namespace

// The same face clip authored as glTF and as FBX gives the model's target the same weights at every time.
TEST(GltfImport, AWeightsClipPlaysAsTheSameBlendClipFromAnFbxFile)
{
    const Vector<uint8> gltfBytes = Bytes(ReadAuthoredClipModel("MorphWeightClip.gltf"));
    ModelAsset gltfModel(GUID::Generate(), "MorphWeightClip.gltf");
    ASSERT_TRUE(ModelAssetFbxTestAccess::LoadGltf(gltfModel, gltfBytes, FbxLoaderOptions{}));
    AnimationClip gltfClip(GUID::Generate(), "MorphWeightClip.gltf");
    ASSERT_TRUE(gltfClip.LoadFromData(gltfBytes));

    const Vector<uint8> fbxBytes = Bytes(kPulseFbx);
    ModelAsset fbxModel(GUID::Generate(), "pulse.fbx");
    ASSERT_TRUE(ModelAssetFbxTestAccess::Load(fbxModel, fbxBytes, FbxLoaderOptions{}));
    AnimationClip fbxClip(GUID::Generate(), "pulse.fbx");
    ASSERT_TRUE(fbxClip.LoadFromData(fbxBytes));

    ASSERT_EQ(gltfModel.GetMeshCount(), 1u);
    ASSERT_EQ(fbxModel.GetMeshCount(), 1u);
    const AnimChannel* fromGltf = MorphChannelOf(gltfClip, gltfModel, "Bulge");
    const AnimChannel* fromFbx = MorphChannelOf(fbxClip, fbxModel, "Bulge");
    ASSERT_NE(fromGltf, nullptr);
    ASSERT_NE(fromFbx, nullptr);
    for (const float time : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f})
    {
        EXPECT_NEAR(Engine::Renderer::SampleMorphWeight(*fromGltf, time),
                    Engine::Renderer::SampleMorphWeight(*fromFbx, time), 1.0e-4f)
            << "at " << time << " s";
    }
}

namespace
{

// A mesh named `name` of one primitive over accessor `accessor`: 0 holds one triangle, 1 two.
std::string LodSceneMesh(std::string_view name, int accessor)
{
    return R"({"name": ")" + std::string(name) + R"(", "primitives": [{"attributes": {"POSITION": )" +
           std::to_string(accessor) + "}}]}";
}

// A node that draws mesh `mesh` and, when `lowerNodes` is not empty, carries MSFT_lod with those ids.
std::string LodSceneNode(int mesh, std::string_view lowerNodes = {})
{
    std::string node = R"({"mesh": )" + std::to_string(mesh);
    if (!lowerNodes.empty())
        node += R"(, "extensions": {"MSFT_lod": {"ids": [)" + std::string(lowerNodes) + "]}}";
    return node + "}";
}

// A glTF of the root nodes `nodes` over the meshes `meshes`.
std::string LodScene(const std::vector<std::string>& nodes, const std::vector<std::string>& meshes)
{
    std::string sceneNodes;
    for (size_t index = 0; index < nodes.size(); ++index)
        sceneNodes += (index > 0 ? "," : "") + std::to_string(index);
    return R"({
  "asset": {"version": "2.0"},
  "extensionsUsed": ["MSFT_lod"],
  "scene": 0, "scenes": [{"nodes": [)" + sceneNodes + R"(]}],
  "nodes": [)" + Join(nodes, ", ") + R"(],
  "meshes": [)" + Join(meshes, ", ") + R"(],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 1]},
                {"bufferView": 0, "componentType": 5126, "count": 6, "type": "VEC3",
                 "min": [0, 0, 0], "max": [2, 2, 2]}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 72}],
  "buffers": [{"byteLength": 72, "uri": "data:application/octet-stream;base64,AACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAABA"}]
})";
}

struct LodSceneLoad
{
    Vector<Mesh> Meshes;
    std::vector<std::string> Lines;
};

// Loads `json` through the glTF loader, capturing the engine's warnings.
LodSceneLoad LoadLodScene(std::string_view json)
{
    LodSceneLoad result;
    ModelAsset asset(GUID::Generate(), "lod_scene.gltf");
    {
        TestLog::ScopedEngineLogCapture capture(&result.Lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("GltfImportTests sink is live");
        EXPECT_TRUE(ModelAssetFbxTestAccess::LoadGltf(asset, Bytes(json), FbxLoaderOptions{}));
        Logger::Log::Flush();
    }
    for (uint32 index = 0; index < asset.GetMeshCount(); ++index)
        result.Meshes.push_back(asset.GetMesh(index));
    return result;
}

// The mesh named `name` that its own node `node` draws, or null.
const Mesh* LodSceneMeshAt(const LodSceneLoad& load, std::string_view name, int32 node)
{
    for (const Mesh& mesh : load.Meshes)
        if (mesh.Name == name && mesh.SourceNodeIndex == node)
            return &mesh;
    return nullptr;
}

size_t LinesSayingANodeOwnsNoSubmeshes(const LodSceneLoad& load)
{
    return static_cast<size_t>(std::count_if(load.Lines.begin(), load.Lines.end(), [](const std::string& line)
                                             { return line.find("owns no submeshes") != std::string::npos; }));
}

} // namespace

TEST(GltfImport, TwoTreesThatShareOneBillboardMeshEachTakeItAsTheirLowerLevel)
{
    const LodSceneLoad load = LoadLodScene(LodScene(
        {LodSceneNode(0, "2"), LodSceneNode(1, "3"), LodSceneNode(2), LodSceneNode(2)},
        {LodSceneMesh("Oak", 0), LodSceneMesh("Pine", 0), LodSceneMesh("Card", 0)}));

    ASSERT_EQ(load.Meshes.size(), 2u);
    for (const char* tree : {"Oak", "Pine"})
    {
        const Mesh* mesh = LodSceneMeshAt(load, tree, tree[0] == 'O' ? 0 : 1);
        ASSERT_NE(mesh, nullptr) << tree;
        EXPECT_TRUE(mesh->HasAuthoredLODs()) << tree;
        ASSERT_EQ(mesh->ExtraLODVertices.size(), 1u) << tree;
        EXPECT_EQ(mesh->ExtraLODVertices[0].size(), 3u) << tree;
        EXPECT_TRUE(mesh->ExtraPlacements.empty()) << tree;
    }
    EXPECT_EQ(LinesSayingANodeOwnsNoSubmeshes(load), 0u);
}

TEST(GltfImport, ALevelsMeshThatAnotherNodeDrawsPlainlyStaysAtThatNodeOnly)
{
    // The plain node comes before the level node, then after it.
    const LodSceneLoad plainFirst = LoadLodScene(LodScene(
        {LodSceneNode(1), LodSceneNode(0, "2"), LodSceneNode(1)},
        {LodSceneMesh("Tree", 0), LodSceneMesh("Rock", 0)}));
    const LodSceneLoad levelFirst = LoadLodScene(LodScene(
        {LodSceneNode(0, "1"), LodSceneNode(1), LodSceneNode(1)},
        {LodSceneMesh("Tree", 0), LodSceneMesh("Rock", 0)}));

    for (const auto& [load, treeNode, rockNode] : {std::tuple{&plainFirst, 1, 0}, std::tuple{&levelFirst, 0, 2}})
    {
        ASSERT_EQ(load->Meshes.size(), 2u) << "rock node " << rockNode;
        const Mesh* tree = LodSceneMeshAt(*load, "Tree", treeNode);
        ASSERT_NE(tree, nullptr) << "rock node " << rockNode;
        EXPECT_EQ(tree->ExtraLODVertices.size(), 1u) << "rock node " << rockNode;
        const Mesh* rock = LodSceneMeshAt(*load, "Rock", rockNode);
        ASSERT_NE(rock, nullptr) << "rock node " << rockNode;
        EXPECT_TRUE(rock->ExtraPlacements.empty()) << "rock node " << rockNode;
        EXPECT_FALSE(rock->Vertices.empty()) << "rock node " << rockNode;
    }
}

// A mesh carries one chain, so the second tree takes the levels of the first, says so, and draws none of its own
// level beside it.
TEST(GltfImport, ATreePlacedTwiceWithTwoChainsKeepsTheFirstChainAndSaysSo)
{
    const LodSceneLoad load = LoadLodScene(LodScene(
        {LodSceneNode(0, "2"), LodSceneNode(0, "3"), LodSceneNode(1), LodSceneNode(2)},
        {LodSceneMesh("Tree", 0), LodSceneMesh("Card", 0), LodSceneMesh("WideCard", 1)}));

    ASSERT_EQ(load.Meshes.size(), 1u);
    const Mesh& tree = load.Meshes[0];
    EXPECT_EQ(tree.Name, "Tree");
    EXPECT_EQ(tree.SourceNodeIndex, 0);
    ASSERT_EQ(tree.ExtraPlacements.size(), 1u);
    EXPECT_EQ(tree.ExtraPlacements[0].SourceNodeIndex, 1);
    ASSERT_EQ(tree.ExtraLODVertices.size(), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(load.Lines, "the mesh keeps those at both nodes"), 1u);
}

TEST(GltfImport, ATreePlacedTwiceWithOneBillboardMeshSharesOneChain)
{
    const LodSceneLoad load = LoadLodScene(LodScene(
        {LodSceneNode(0, "2"), LodSceneNode(0, "3"), LodSceneNode(1), LodSceneNode(1)},
        {LodSceneMesh("Tree", 0), LodSceneMesh("Card", 0)}));

    ASSERT_EQ(load.Meshes.size(), 1u);
    const Mesh& tree = load.Meshes[0];
    EXPECT_EQ(tree.SourceNodeIndex, 0);
    ASSERT_EQ(tree.ExtraPlacements.size(), 1u);
    EXPECT_EQ(tree.ExtraPlacements[0].SourceNodeIndex, 1);
    EXPECT_EQ(tree.ExtraLODVertices.size(), 1u);
    EXPECT_EQ(LinesSayingANodeOwnsNoSubmeshes(load), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(load.Lines, "the mesh keeps those at both nodes"), 0u);
}

TEST(GltfImport, ALevelNodeThatDrawsTheLod0MeshKeepsTheMeshWholeAndStopsDrawingIt)
{
    const LodSceneLoad load = LoadLodScene(LodScene({LodSceneNode(0, "1"), LodSceneNode(0)},
                                                    {LodSceneMesh("Tree", 0)}));

    ASSERT_EQ(load.Meshes.size(), 1u);
    const Mesh& tree = load.Meshes[0];
    EXPECT_EQ(tree.SourceNodeIndex, 0);
    EXPECT_TRUE(tree.ExtraPlacements.empty());
    EXPECT_FALSE(tree.Vertices.empty());
    EXPECT_FALSE(tree.HasAuthoredLODs());
}

TEST(GltfImport, TwoGroupsThatNameEachOtherAsALevelKeepTheFirstChain)
{
    const LodSceneLoad load = LoadLodScene(LodScene({LodSceneNode(0, "1"), LodSceneNode(1, "0")},
                                                    {LodSceneMesh("Tree", 0), LodSceneMesh("Card", 0)}));

    ASSERT_EQ(load.Meshes.size(), 1u);
    EXPECT_EQ(load.Meshes[0].Name, "Tree");
    EXPECT_FALSE(load.Meshes[0].Vertices.empty());
    EXPECT_EQ(load.Meshes[0].ExtraLODVertices.size(), 1u);
}

TEST(GltfImport, AGroupThatNamesItsOwnNodeAsALevelKeepsItsMeshAtThatNode)
{
    const LodSceneLoad load = LoadLodScene(LodScene({LodSceneNode(0, "0")}, {LodSceneMesh("Tree", 0)}));

    ASSERT_EQ(load.Meshes.size(), 1u);
    EXPECT_EQ(load.Meshes[0].SourceNodeIndex, 0);
    EXPECT_FALSE(load.Meshes[0].Vertices.empty());
    EXPECT_FALSE(load.Meshes[0].HasAuthoredLODs());
}

} // namespace GameEngine
