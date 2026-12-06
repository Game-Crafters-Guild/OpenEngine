#include "PropContent.h"

#include "BenchFiles.h"
#include "GlbWriter.h"
#include "PropLayout.h"
#include "PropModels.h"
#include "TreeLevel.h"

#include "Scene/SceneValue.h"

#include <array>
#include <string>

namespace GameEngine::ForestBench
{
namespace
{

// A prop: one model with a single mesh, drawn with one material.
struct PropModel
{
    std::string_view Name;
    std::string_view MeshName;
    std::string_view Material;
    BenchMesh (*MakeMesh)();
};

constexpr std::string_view kPropMaterial = "Materials/Prop.material";
constexpr std::string_view kLampMaterial = "Materials/Lamp.material";
constexpr std::string_view kBuildingMaterial = "Materials/Building.material";
constexpr double kMaterialRoughness = 0.8;
// Props are dark on the light ground, so a prop of 1 px still stands out in a capture.
constexpr double kPropGrey = 0.08;
// The building is light, so the ledges' shadows on its walls and its fins' shadows read clearly.
constexpr double kBuildingGrey = 0.6;
// A lamp is an emissive box with a warm color, about ten times as bright as sunlit ground.
constexpr MaterialEmission kLampEmission = {1.0, 0.85, 0.6, 1e5f};

// In the order of PropKind after the sapling, which is a tree prefab and not a prop model.
constexpr std::array<PropModel, 3> kPropModels = {{
    {"pole", "Pole", kPropMaterial, &MakePoleMesh},
    {"crate", "Crate", kPropMaterial, &MakeCrateMesh},
    {"lamp", "Lamp", kLampMaterial, &MakeLampMesh},
}};
// The model of the building scene's small casters, scaled per caster.
constexpr const PropModel& kCasterModel = kPropModels[static_cast<std::size_t>(PropKind::Crate) - 1];
// The building's levels are authored: BuildingGlb writes them all.
constexpr std::string_view kBuildingModel = "building";
constexpr std::string_view kBuildingMeshName = "Building";

constexpr std::string_view kPropScene = "props_size_cull";
constexpr std::string_view kBuildingScene = "building_cascades";

// The material each written .glb names. The scenes draw with the project materials above.
const GlbMaterial kPropGlbMaterial = {"Prop", kPropGrey, kPropGrey, kPropGrey, kMaterialRoughness, false};
const GlbMaterial kBuildingGlbMaterial = {"Building", kBuildingGrey, kBuildingGrey, kBuildingGrey,
                                          kMaterialRoughness, false};

std::string PropModelPath(std::string_view model)
{
    return "Props/" + std::string(model) + ".glb";
}

std::vector<std::uint8_t> PropModelGlb(const PropModel& model)
{
    GlbWriter writer;
    const std::uint32_t material = writer.AddMaterial(kPropGlbMaterial);
    writer.AddMesh(std::string(model.MeshName), model.MakeMesh(), material);
    return writer.Finish();
}

std::vector<std::uint8_t> BuildingGlb()
{
    GlbWriter writer;
    const std::uint32_t material = writer.AddMaterial(kBuildingGlbMaterial);
    for (std::uint32_t level = 0; level < kBuildingLevelCount; ++level)
    {
        const std::string suffix = level == 0 ? std::string() : "_LOD" + std::to_string(level);
        writer.AddMesh(std::string(kBuildingMeshName) + suffix, MakeBuildingLevel(level), material);
    }
    return writer.Finish();
}

// An entity that draws mesh `meshName` of the model at `modelPath` with `material`, standing at
// `position`, at a uniform `scale`.
void AppendMeshEntity(std::string& text, const std::string& id, std::string_view modelPath, std::string_view meshName,
                      std::string_view material, const Mathematics::Vector3& position, float scale)
{
    text += "\n[entity id=" + Scene::FormatQuoted(id) + "]\n";
    text += "Name.value = " + Scene::FormatQuoted(id) + "\n";
    text += "MeshRenderer.meshAsset = " + AssetRef(modelPath) + "\n";
    text += "MeshRenderer.meshName = " + Scene::FormatQuoted(meshName) + "\n";
    text += "MeshRenderer.material = " + AssetRef(material) + "\n";
    text += "Transform.position = " + Scene::FormatFloat3(position.x, position.y, position.z) + "\n";
    if (scale != 1.0f)
        text += "Transform.scale = " + Scene::FormatFloat3(scale, scale, scale) + "\n";
}

// The bounding spheres of the prop scene's kinds, in the order of PropKind.
std::array<PropSphere, kPropKindCount> PropSpheres(std::uint64_t treeSeed)
{
    const PropSphere leaves = MeshSphere(BuildTreeLevel(treeSeed, 0).Leaves);
    const PropSphere sapling = {leaves.Radius * kSaplingScale, leaves.CenterHeight * kSaplingScale};
    return {sapling, MeshSphere(MakePoleMesh()), MeshSphere(MakeCrateMesh()), MeshSphere(MakeLampMesh())};
}

// Rows of saplings, poles, crates and lamps whose spheres are kPropRowSizesPx reference pixels across
// from the `sizes` pose (PropLayout.h). Entity ids name the kind, the size and the object.
std::vector<std::uint8_t> PropSceneFile(const SaplingSource& sapling)
{
    const PropLayout layout = LayoutProps(PropSpheres(sapling.TreeSeed));
    std::string text;
    text += "[scene name=" + Scene::FormatQuoted(kPropScene) + " version=1]\n";
    text += "[resource id=\"p0\" path=" + Scene::FormatQuoted(sapling.PrefabPath) + "]\n";
    AppendLightingAndGround(text, layout.HalfExtent);
    constexpr std::array<std::string_view, kPropKindCount> kKindNames = {"sapling", "pole", "crate", "lamp"};
    // In the order of kPropRowSizesPx.
    constexpr std::array<std::string_view, kPropRowSizesPx.size()> kSizeNames = {"3px", "2px", "1p5px", "1p2px",
                                                                                  "1px"};
    const std::uint32_t rowLength = kPropObjectsPerRow;
    for (std::uint32_t index = 0; index < layout.Objects.size(); ++index)
    {
        const PropPlacement& object = layout.Objects[index];
        const auto kind = static_cast<std::uint32_t>(object.Kind);
        const std::uint32_t size = (index / rowLength) % kPropRowSizesPx.size();
        const std::string id = std::string(kKindNames[kind]) + "_" + std::string(kSizeNames[size]) + "_" +
                               std::to_string(index % rowLength);
        if (object.Kind == PropKind::Sapling)
        {
            text += "\n[prefab id=" + Scene::FormatQuoted(id) + " source=\"p0\"]\n";
            text += "Transform.position = " +
                    Scene::FormatFloat3(object.Position.x, object.Position.y, object.Position.z) + "\n";
            text += "Transform.scale = " + Scene::FormatFloat3(kSaplingScale, kSaplingScale, kSaplingScale) + "\n";
            continue;
        }
        const PropModel& model = kPropModels[kind - 1];
        AppendMeshEntity(text, id, PropModelPath(model.Name), model.MeshName, model.Material, object.Position, 1.0f);
    }
    return ToBytes(text);
}

// The building at the origin on open ground, and beside it the small casters of each cascade
// (PropLayout.h); the cascade poses of Poses.json look at it.
std::vector<std::uint8_t> BuildingSceneFile()
{
    std::string text;
    text += "[scene name=" + Scene::FormatQuoted(kBuildingScene) + " version=1]\n";
    AppendLightingAndGround(text, kBuildingSceneHalfExtent);
    AppendMeshEntity(text, "building", PropModelPath(kBuildingModel), kBuildingMeshName, kBuildingMaterial,
                     Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1.0f);
    // In the order of kCasterSizesInTexels.
    constexpr std::array<std::string_view, kCasterSizesInTexels.size()> kCasterSizeNames = {"0p5texel", "1texel",
                                                                                            "2texel"};
    const std::vector<CasterPlacement> casters = LayoutCascadeCasters(MeshSphere(kCasterModel.MakeMesh()));
    for (std::uint32_t index = 0; index < casters.size(); ++index)
    {
        const CasterPlacement& caster = casters[index];
        const std::string id = "caster_c" + std::to_string(caster.Cascade) + "_" +
                               std::string(kCasterSizeNames[index % kCasterSizesInTexels.size()]);
        AppendMeshEntity(text, id, PropModelPath(kCasterModel.Name), kCasterModel.MeshName, kPropMaterial,
                         caster.Position, caster.Scale);
    }
    return ToBytes(text);
}

} // namespace

void AppendPropContent(std::vector<GeneratedFile>& files, SceneSet scenes, const SaplingSource& sapling)
{
    for (const PropModel& model : kPropModels)
        files.push_back({"Assets/" + PropModelPath(model.Name), PropModelGlb(model)});
    files.push_back({"Assets/" + PropModelPath(kBuildingModel), BuildingGlb()});
    files.push_back({"Assets/" + std::string(kPropMaterial),
                     MaterialFile({.Name = "Bench Prop", .Grey = kPropGrey, .Roughness = kMaterialRoughness})});
    files.push_back({"Assets/" + std::string(kLampMaterial),
                     MaterialFile({.Name = "Bench Lamp", .Grey = kPropGrey, .Roughness = kMaterialRoughness,
                                   .Emission = kLampEmission})});
    files.push_back({"Assets/" + std::string(kBuildingMaterial),
                     MaterialFile({.Name = "Bench Building", .Grey = kBuildingGrey, .Roughness = kMaterialRoughness})});
    if (scenes != SceneSet::Default)
        return;
    files.push_back({"Assets/Scenes/" + std::string(kPropScene) + ".scene", PropSceneFile(sapling)});
    files.push_back({"Assets/Scenes/" + std::string(kBuildingScene) + ".scene", BuildingSceneFile()});
}

} // namespace GameEngine::ForestBench
