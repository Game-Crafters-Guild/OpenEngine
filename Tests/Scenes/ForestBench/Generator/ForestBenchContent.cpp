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

// The models a forest's trees use: tree_v0, all seven models picked per tree, or tree_v0 with sparse leaves.
enum class ModelSet : std::uint8_t
{
    One,
    Mixed,
    Sparse,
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
std::vector<std::uint8_t> TreeMaterialFile(std::string_view name, MaterialAlphaMode alphaMode, std::string_view texture)
{
    MaterialDescription material;
    material.Name = name;
    material.AlphaMode = alphaMode;
    material.DoubleSided = alphaMode == MaterialAlphaMode::Mask;
    material.Grey = kTreeMaterialGrey;
    material.Roughness = kTreeMaterialRoughness;
    material.AlphaCutoff = kLeafAlphaCutoff;
    material.AlbedoTexture = texture;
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
    case ModelSet::Mixed:
        break;
    }
    std::vector<std::string_view> prefabs;
    for (const TreeModel& model : kModels)
        prefabs.push_back(model.Name);
    return prefabs;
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
                     TreeMaterialFile("Forest Bark", MaterialAlphaMode::Opaque, kBarkTexture)});
    files.push_back({"Assets/" + std::string(kLeavesMaterial),
                     TreeMaterialFile("Forest Leaves", MaterialAlphaMode::Mask, kDenseLeafTexture)});
    files.push_back({"Assets/" + std::string(kSparseLeavesMaterial),
                     TreeMaterialFile("Forest Leaves Sparse", MaterialAlphaMode::Mask, kSparseLeafTexture)});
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
