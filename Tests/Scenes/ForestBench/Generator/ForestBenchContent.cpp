#include "ForestBenchContent.h"

#include "BenchFiles.h"
#include "ForestLayout.h"
#include "GlbWriter.h"
#include "PropContent.h"
#include "TreeLevel.h"
#include "TreeTextures.h"

#include "AssetCore/GUID.h"
#include "AssetDatabase/AssetRecord.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetRegistry.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Mathematics/Transcendental.h"
#include "Scene/SceneValue.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

namespace GameEngine::ForestBench
{
namespace
{

struct TreeModel
{
    std::string_view Name;
    std::uint64_t Seed;
    /// 1: level 0 only, the importer makes the coarser levels. kTreeLevelCount: the file holds them.
    std::uint32_t AuthoredLevels;
};

// tree_v0 holds the generator's levels: the impostor check compares against the coarsest level, and the
// importer's coarsest level of this tree is darker than its impostor. tree_v1 to tree_v5 keep the importer's.
constexpr std::array<TreeModel, 7> kModels = {{
    {"tree_v0", 1000, kTreeLevelCount},
    {"tree_v1", 1001, 1},
    {"tree_v2", 1002, 1},
    {"tree_v3", 1003, 1},
    {"tree_v4", 1004, 1},
    {"tree_v5", 1005, 1},
    {"tree_authored", 2000, kTreeLevelCount},
}};

constexpr std::string_view kBarkTexture = "Trees/bark.png";
constexpr std::string_view kDenseLeafTexture = "Trees/leaf_dense.png";
constexpr std::string_view kSparseLeafTexture = "Trees/leaf_sparse.png";
constexpr std::uint64_t kBarkTextureSeed = 3;
constexpr std::uint64_t kDenseLeafSeed = 7;
constexpr std::uint64_t kSparseLeafSeed = 13;
// The two leaf textures bracket the alpha coverage of real leaf atlases.
constexpr float kDenseLeafCoverage = 0.60f;
constexpr float kSparseLeafCoverage = 0.13f;

constexpr std::string_view kBarkMaterial = "Materials/Bark.material";
constexpr std::string_view kLeavesMaterial = "Materials/Leaves.material";
constexpr std::string_view kSparseLeavesMaterial = "Materials/LeavesSparse.material";
constexpr float kLeafAlphaCutoff = 0.5f;
// The textured tree materials are white, so the texture alone gives their color.
constexpr double kTreeMaterialGrey = 1.0;
constexpr double kTreeMaterialRoughness = 0.85;

// The materials each tree .glb names: an opaque bark and a masked, double-sided leaf. The prefabs draw
// with the project materials above.
const GlbMaterial kBarkGlbMaterial = {"Bark", 0.35, 0.25, 0.18, 0.9, false};
const GlbMaterial kLeavesGlbMaterial = {"Leaves", 0.25, 0.5, 0.18, 0.8, true};

// The project's asset database, beside its Assets folder.
constexpr std::string_view kAssetDatabaseFile = "AssetDatabase.assetdb";

// tree_v0 with the sparse leaf material, for the masked-leaf cost at low alpha coverage.
constexpr std::string_view kSparsePrefabName = "tree_v0_sparse";

// The swaying leaves: a shader graph that draws the dense leaf texture as the Leaves material does at its white
// base color, and moves each vertex with a Wind Sway node. A material with a vertex offset makes its rows dynamic
// shadow casters, so the swaying scene measures what moving leaves cost the shadow cache.
constexpr std::string_view kSwayingLeavesGraph = "Materials/LeavesSwaying.glsl";
// The graph's path as the material names it: relative to the material's folder.
constexpr std::string_view kSwayingLeavesGraphBesideMaterial = "LeavesSwaying.glsl";
constexpr std::string_view kSwayingLeavesMaterial = "Materials/LeavesSwaying.material";
constexpr std::string_view kSwayingPrefabName = "tree_v0_swaying";
// The offset is Amplitude x the vertex height in the mesh, so the top of the crown moves about 0.2 m.
constexpr std::string_view kSwayingLeavesGraphText =
    "// The forest bench's swaying leaves. The @sg-* tag block is authoritative; the engine generates the body.\n"
    "//\n"
    "// @sg-graph     LeavesSwaying\n"
    "// @sg-version   1\n"
    "// @sg-stage     both\n"
    "// @sg-lighting  StandardPBR\n"
    "//\n"
    "// @sg-node      surface_in  type=EngineInput     pos=(0,0)\n"
    "// @sg-node      leaf        type=SampleTexture2D pos=(220,0) tex=albedoMap\n"
    "// @sg-node      roughness   type=FloatConstant   pos=(220,200) value=0.85\n"
    "// @sg-node      surface_out type=SurfaceOutput   pos=(480,0)\n"
    "// @sg-edge      surface_in.UV0 -> leaf.uv\n"
    "// @sg-edge      leaf.rgb -> surface_out.BaseColor\n"
    "// @sg-edge      leaf.a -> surface_out.Opacity\n"
    "// @sg-edge      roughness.value -> surface_out.Roughness\n"
    "//\n"
    "// @sg-node      vertex_in   type=EngineInput     pos=(0,320)\n"
    "// @sg-node      wind        type=WindSway        pos=(220,320) amplitude=0.01 frequency=1.5\n"
    "// @sg-node      vertex_out  type=VertexOutput    pos=(480,320)\n"
    "// @sg-edge      vertex_in.Position -> wind.localPos\n"
    "// @sg-edge      vertex_in.Time -> wind.time\n"
    "// @sg-edge      wind.offset -> vertex_out.PositionOffset\n";
// The swaying scene's one global Wind Volume, in meters per second.
constexpr std::string_view kSwayingWindSpeed = "8";

// The models a forest's trees use: tree_v0, all seven models picked per tree, tree_v0 with sparse leaves, or
// tree_v0 with swaying leaves.
enum class ModelSet : std::uint8_t
{
    One,
    Mixed,
    Sparse,
    Swaying,
};

struct ForestScene
{
    std::string_view Name;
    ModelSet Models;
    std::uint32_t TreeCount;
    SceneSet Set;
};

constexpr std::array<ForestScene, 9> kScenes = {{
    {"forest_one_1000", ModelSet::One, 1000, SceneSet::Default},
    {"forest_mixed_1000", ModelSet::Mixed, 1000, SceneSet::Default},
    {"forest_sparse_1000", ModelSet::Sparse, 1000, SceneSet::Default},
    {"forest_one_10000", ModelSet::One, 10000, SceneSet::Default},
    {"forest_mixed_10000", ModelSet::Mixed, 10000, SceneSet::Default},
    {"forest_sparse_10000", ModelSet::Sparse, 10000, SceneSet::Default},
    {"forest_one_100000", ModelSet::One, 100000, SceneSet::Default},
    {"forest_mixed_100000", ModelSet::Mixed, 100000, SceneSet::Default},
    {"forest_one_400000", ModelSet::One, 400000, SceneSet::Largest},
}};

// The trees, places and seed of forest_one_10000 with swaying leaves, under one global Wind Volume.
constexpr ForestScene kSwayingScene = {"forest_swaying_10000", ModelSet::Swaying, 10000, SceneSet::Default};

std::string ModelPath(std::string_view model)
{
    return "Trees/" + std::string(model) + ".glb";
}

std::string PrefabPath(std::string_view prefab)
{
    return "Prefabs/" + std::string(prefab) + ".prefab";
}

std::vector<std::uint8_t> TreeModelGlb(const TreeModel& model)
{
    std::vector<TreeLevel> levels;
    for (std::uint32_t level = 0; level < model.AuthoredLevels; ++level)
        levels.push_back(BuildTreeLevel(model.Seed, level));
    GlbWriter writer;
    const std::uint32_t bark = writer.AddMaterial(kBarkGlbMaterial);
    const std::uint32_t leaves = writer.AddMaterial(kLeavesGlbMaterial);
    for (std::uint32_t level = 0; level < model.AuthoredLevels; ++level)
    {
        const std::string suffix = level == 0 ? std::string() : "_LOD" + std::to_string(level);
        writer.AddMesh("Bark" + suffix, levels[level].Bark, bark);
        writer.AddMesh("Leaves" + suffix, levels[level].Leaves, leaves);
    }
    return writer.Finish();
}

// A white tree material drawn with `texture`; a masked material is double-sided.
MaterialDescription TreeMaterial(std::string_view name, MaterialAlphaMode alphaMode, std::string_view texture)
{
    MaterialDescription material;
    material.Name = name;
    material.AlphaMode = alphaMode;
    material.DoubleSided = alphaMode == MaterialAlphaMode::Mask;
    material.Grey = kTreeMaterialGrey;
    material.Roughness = kTreeMaterialRoughness;
    material.AlphaCutoff = kLeafAlphaCutoff;
    material.AlbedoTexture = texture;
    return material;
}

// The dense leaves drawn by the swaying graph.
std::vector<std::uint8_t> SwayingLeavesMaterialFile()
{
    MaterialDescription material = TreeMaterial("Forest Leaves Swaying", MaterialAlphaMode::Mask, kDenseLeafTexture);
    material.SurfaceShader = kSwayingLeavesGraphBesideMaterial;
    return MaterialFile(material);
}

std::vector<std::uint8_t> PrefabFile(std::string_view prefab, std::string_view model, std::string_view leavesMaterial)
{
    const std::string modelRef = AssetRef(ModelPath(model));
    std::string text;
    text += "[prefab name=" + Scene::FormatQuoted(prefab) + " version=1]\n";
    text += "[entity id=\"root\"]\n";
    // The far mark, as the model placement path writes it on the root of a placed model.
    text += "FarRepresentation.Model = " + modelRef + "\n";
    text += "Name.value = " + Scene::FormatQuoted(prefab) + "\n";
    text += "Transform.position = (0, 0, 0)\n";
    // Each child has its own Transform line, so it composes its world transform from the root.
    text += "\n[entity id=\"bark\" parent=\"root\"]\n";
    text += "Name.value = \"Bark\"\n";
    text += "Transform.position = (0, 0, 0)\n";
    text += "MeshRenderer.meshAsset = " + modelRef + "\n";
    text += "MeshRenderer.meshName = \"Bark\"\n";
    text += "MeshRenderer.material = " + AssetRef(kBarkMaterial) + "\n";
    text += "\n[entity id=\"leaves\" parent=\"root\"]\n";
    text += "Name.value = \"Leaves\"\n";
    text += "Transform.position = (0, 0, 0)\n";
    text += "MeshRenderer.meshAsset = " + modelRef + "\n";
    text += "MeshRenderer.meshName = \"Leaves\"\n";
    text += "MeshRenderer.material = " + AssetRef(leavesMaterial) + "\n";
    return ToBytes(text);
}

// The asset database with the Impostor switch on for every tree model, written by the engine's own store; the
// editor adds the project's other files when it scans them.
std::vector<std::uint8_t> AssetDatabaseFile()
{
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    for (const TreeModel& model : kModels)
    {
        AssetDatabase::AssetRecord record;
        record.path = ModelPath(model.Name);
        record.guid = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, record.path);
        record.type = AssetType::Model;
        record.typeId = "Model";
        record.kv[kLodImpostorMetaKey] = "1";
        store.UpsertAsset(record, nullptr);
    }
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / ("forest-bench-assetdb-" + GUID::Generate().ToCompactString());
    std::filesystem::create_directories(folder);
    const std::filesystem::path file = folder / kAssetDatabaseFile;
    std::vector<std::uint8_t> bytes;
    if (store.SaveToFile(file, nullptr))
    {
        std::ifstream stream(file, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    return bytes;
}

std::vector<std::string_view> ScenePrefabs(ModelSet models)
{
    switch (models)
    {
    case ModelSet::One:
        return {kModels[0].Name};
    case ModelSet::Sparse:
        return {kSparsePrefabName};
    case ModelSet::Swaying:
        return {kSwayingPrefabName};
    case ModelSet::Mixed:
        break;
    }
    std::vector<std::string_view> prefabs;
    for (const TreeModel& model : kModels)
        prefabs.push_back(model.Name);
    return prefabs;
}

// One global Wind Volume at kSwayingWindSpeed, with the component's other defaults.
void AppendGlobalWind(std::string& text)
{
    text += "\n[entity id=\"wind\"]\n";
    text += "Name.value = \"Wind\"\n";
    text += "Transform.position = (0, 0, 0)\n";
    text += "WindVolume.isGlobal = true\n";
    text += "WindVolume.speed = " + std::string(kSwayingWindSpeed) + "\n";
}

std::vector<std::uint8_t> SceneFile(const ForestScene& scene)
{
    const ForestLayout layout = LayoutForest(scene.TreeCount);
    const std::vector<std::string_view> prefabs = ScenePrefabs(scene.Models);
    std::string text;
    text += "[scene name=" + Scene::FormatQuoted(scene.Name) + " version=1]\n";
    for (std::size_t prefab = 0; prefab < prefabs.size(); ++prefab)
        text += "[resource id=\"p" + std::to_string(prefab) + "\" path=" + Scene::FormatQuoted(PrefabPath(prefabs[prefab])) + "]\n";
    AppendLightingAndGround(text, layout.HalfExtent);
    if (scene.Models == ModelSet::Swaying)
        AppendGlobalWind(text);
    const auto lastPrefab = static_cast<std::uint32_t>(prefabs.size() - 1);
    for (std::uint32_t tree = 0; tree < layout.Trees.size(); ++tree)
    {
        const TreePlacement& placement = layout.Trees[tree];
        const auto prefab = std::min(static_cast<std::uint32_t>(placement.ModelPick * static_cast<float>(prefabs.size())), lastPrefab);
        const float halfYaw = placement.Yaw * 0.5f;
        text += "\n[prefab id=\"t" + std::to_string(tree) + "\" source=\"p" + std::to_string(prefab) + "\"]\n";
        text += "Transform.position = " + Scene::FormatFloat3(placement.Position.x, placement.Position.y, placement.Position.z) + "\n";
        text += "Transform.rotation = " + Scene::FormatFloat4(0.0f, Math::Sin(halfYaw), 0.0f, Math::Cos(halfYaw)) + "\n";
        text += "Transform.scale = " + Scene::FormatFloat3(placement.Scale, placement.Scale, placement.Scale) + "\n";
    }
    return ToBytes(text);
}

} // namespace

std::vector<GeneratedFile> GenerateForestBench(SceneSet scenes)
{
    std::vector<GeneratedFile> files;
    files.push_back({std::string(kAssetDatabaseFile), AssetDatabaseFile()});
    for (const TreeModel& model : kModels)
        files.push_back({"Assets/" + ModelPath(model.Name), TreeModelGlb(model)});
    files.push_back({"Assets/" + std::string(kBarkTexture), MakeBarkTexturePng(kBarkTextureSeed)});
    files.push_back({"Assets/" + std::string(kDenseLeafTexture), MakeLeafTexture(kDenseLeafSeed, kDenseLeafCoverage).Png});
    files.push_back({"Assets/" + std::string(kSparseLeafTexture), MakeLeafTexture(kSparseLeafSeed, kSparseLeafCoverage).Png});
    files.push_back({"Assets/" + std::string(kBarkMaterial),
                     MaterialFile(TreeMaterial("Forest Bark", MaterialAlphaMode::Opaque, kBarkTexture))});
    files.push_back({"Assets/" + std::string(kLeavesMaterial),
                     MaterialFile(TreeMaterial("Forest Leaves", MaterialAlphaMode::Mask, kDenseLeafTexture))});
    files.push_back({"Assets/" + std::string(kSparseLeavesMaterial),
                     MaterialFile(TreeMaterial("Forest Leaves Sparse", MaterialAlphaMode::Mask, kSparseLeafTexture))});
    for (const TreeModel& model : kModels)
        files.push_back({"Assets/" + PrefabPath(model.Name), PrefabFile(model.Name, model.Name, kLeavesMaterial)});
    files.push_back({"Assets/" + PrefabPath(kSparsePrefabName), PrefabFile(kSparsePrefabName, kModels[0].Name, kSparseLeavesMaterial)});
    for (const ForestScene& scene : kScenes)
    {
        if (scene.Set == scenes)
            files.push_back({"Assets/Scenes/" + std::string(scene.Name) + ".scene", SceneFile(scene)});
    }
    // The prop content follows the forest content, so every forest file keeps its place and its bytes.
    const std::string saplingPrefab = PrefabPath(kModels[0].Name);
    AppendPropContent(files, scenes, {saplingPrefab, kModels[0].Seed});
    // The swaying content follows the prop content, so every earlier file keeps its place and its bytes.
    files.push_back({"Assets/" + std::string(kSwayingLeavesGraph), ToBytes(kSwayingLeavesGraphText)});
    files.push_back({"Assets/" + std::string(kSwayingLeavesMaterial), SwayingLeavesMaterialFile()});
    files.push_back({"Assets/" + PrefabPath(kSwayingPrefabName),
                     PrefabFile(kSwayingPrefabName, kModels[0].Name, kSwayingLeavesMaterial)});
    if (kSwayingScene.Set == scenes)
        files.push_back({"Assets/Scenes/" + std::string(kSwayingScene.Name) + ".scene", SceneFile(kSwayingScene)});
    return files;
}

bool WriteGeneratedFiles(const std::filesystem::path& projectRoot, const std::vector<GeneratedFile>& files,
                         std::string& outError)
{
    for (const GeneratedFile& file : files)
    {
        const std::filesystem::path path = projectRoot / std::filesystem::path(file.Path);
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error)
        {
            outError = "cannot create the folder " + path.parent_path().string() + ": " + error.message();
            return false;
        }
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(file.Bytes.data()), static_cast<std::streamsize>(file.Bytes.size()));
        stream.close();
        if (stream.fail())
        {
            outError = "cannot write " + path.string();
            return false;
        }
    }
    return true;
}

} // namespace GameEngine::ForestBench
