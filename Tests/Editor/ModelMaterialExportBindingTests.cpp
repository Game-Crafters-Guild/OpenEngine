// A model dropped into a scene still draws its materials while the drop runs the material export:
// the spawned parts hold no material of their own, and the export binds each such part to the
// .material file it writes for the slot its submesh draws. A part that holds its own material keeps it.

#include <gtest/gtest.h>

#include "Assets/AssetCreation.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"

#include "../TestTempDir.h"
#include "SharedEditorEngineTest.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

using namespace GameEngine;
using GameEngine::TestUtils::MakeUniqueTempDirectory;

namespace
{

// Two one-triangle meshes, the first drawn with material "Bark", the second with "Leaves".
constexpr const char* kTreeGltf = R"({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"name": "Trunk", "mesh": 0}, {"name": "Crown", "mesh": 1}],
  "meshes": [
    {"name": "Trunk", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]},
    {"name": "Crown", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 1}]}
  ],
  "materials": [{"name": "Bark"}, {"name": "Leaves"}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36},
    {"buffer": 0, "byteOffset": 36, "byteLength": 6}
  ],
  "buffers": [{"uri": "tree.bin", "byteLength": 42}]
})";

// The byte length of the position view of kTreeGltf: accessor 0 holds three VEC3 positions of float.
constexpr std::size_t kPositionViewBytes = 36;

void WriteTree(const std::filesystem::path& folder)
{
    std::ofstream(folder / "tree.gltf", std::ios::binary) << kTreeGltf;
    const std::array<Mathematics::Vector3, 3> positions{Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                                                        Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                                        Mathematics::Vector3(0.0f, 1.0f, 0.0f)};
    static_assert(sizeof(positions) == kPositionViewBytes);
    const std::array<std::uint16_t, 3> indices{0, 1, 2};
    std::ofstream buffer(folder / "tree.bin", std::ios::binary);
    buffer.write(reinterpret_cast<const char*>(positions.data()), sizeof(positions));
    buffer.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
}

ECS::EntityHandle SpawnPart(ECS::World& world, const GUID& model, uint32 submesh, const GUID& ownMaterial)
{
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(model);
    renderer.meshId = submesh;
    if (!ownMaterial.IsNull())
        renderer.materialAssetGuid.Set(ownMaterial);
    return world.Create<Components::MeshRenderer>(renderer).GetHandle();
}

GUID MaterialOf(ECS::World& world, ECS::EntityHandle part)
{
    return world.GetComponent<Components::MeshRenderer>(part)->materialAssetGuid.ToGuid();
}

} // namespace

class ModelMaterialExportBindingTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }

        s_Root = MakeUniqueTempDirectory("model_material_export_binding");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "modelmaterialexport";
        source.Root = s_Root;
        // A store of its own, so the test can write a model's import setting.
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("modelmaterialexport");
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    static std::filesystem::path s_Root;
};

std::filesystem::path ModelMaterialExportBindingTests::s_Root;

TEST_F(ModelMaterialExportBindingTests, ADropBindsEachPartWithNoMaterialToItsSlotsFile)
{
    WriteTree(s_Root);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(s_Root / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    const GUID chosen = GUID::Generate();
    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    const ECS::EntityHandle painted = SpawnPart(world, tree, 1, chosen);

    Editor::ExportModelMaterials(s_Root / "tree.gltf", tree, {trunk, crown, painted}, world, assets);

    const GUID bark = assets.ResolveAssetGuid(s_Root / "Materials" / "Bark.material");
    const GUID leaves = assets.ResolveAssetGuid(s_Root / "Materials" / "Leaves.material");
    ASSERT_FALSE(bark.IsNull()) << "the export writes one file per slot";
    ASSERT_FALSE(leaves.IsNull());
    EXPECT_EQ(MaterialOf(world, trunk), bark);
    EXPECT_EQ(MaterialOf(world, crown), leaves);
    EXPECT_EQ(MaterialOf(world, painted), chosen) << "a part's own material is not replaced";

    // A second drop of the same model takes the export's session cache and binds the same way.
    const ECS::EntityHandle secondTrunk = SpawnPart(world, tree, 0, GUID::Null());
    Editor::ExportModelMaterials(s_Root / "tree.gltf", tree, {secondTrunk}, world, assets);
    EXPECT_EQ(MaterialOf(world, secondTrunk), bark);
}

// A slot that the model's slot table assigns keeps its parts following the assigned material: the drop
// binds only the parts of the other slots to their exported files.
TEST_F(ModelMaterialExportBindingTests, ADropLeavesThePartsOfAnAssignedSlotFollowingTheModel)
{
    const std::filesystem::path folder = s_Root / "assigned";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    std::ofstream(folder / "Stone.material", std::ios::binary)
        << R"({"lightingModel": "StandardPBR", "materialName": "Stone", "schemaVersion": 3,)"
        << R"( "surfaceShader": "Surfaces/standard_pbr.glsl"})";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    const GUID stone = assets.ResolveAssetGuid(folder / "Stone.material");
    ASSERT_FALSE(tree.IsNull());
    ASSERT_FALSE(stone.IsNull());
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(folder / "tree.gltf", kModelMaterialSlotsMetaKey,
                                                  "[(\"Bark\", 0, [guid=\"" + stone.ToString() + "\"])]"));

    ECS::World world;
    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk, crown}, world, assets);

    EXPECT_TRUE(MaterialOf(world, trunk).IsNull()) << "the Bark part follows its slot's assigned material";
    EXPECT_EQ(MaterialOf(world, crown), assets.ResolveAssetGuid(folder / "Materials" / "Leaves.material"));
}
