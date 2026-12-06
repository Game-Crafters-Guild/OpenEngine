// A model's material slot table reaches the parts that hold no material of their own: the key
// (assets.model.materialSlots) decides each submesh entry's FollowMaterial when the model registers, and a
// reload of the model builds it again from the key as it is then.

#include <gtest/gtest.h>

#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelMaterialSlotTable.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"

#include "EngineLogCapture.h"
#include "TestDeviceHelper.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{
namespace fs = std::filesystem;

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

constexpr const char* kStoneMaterial = R"({
  "lightingModel": "StandardPBR",
  "materialName": "Stone",
  "schemaVersion": 3,
  "surfaceShader": "Surfaces/standard_pbr.glsl"
})";

void WriteTreeBuffer(const fs::path& path)
{
    const std::array<float, 9> positions{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    const std::array<uint16_t, 3> indices{0, 1, 2};
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(positions.data()), sizeof(positions));
    out.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
}

std::string SlotTable(const char* slotName, int slotIndex, const GUID& material)
{
    return "[(\"" + std::string(slotName) + "\", " + std::to_string(slotIndex) + ", [path=\"Stone.material\" guid=\"" +
           material.ToString() + "\"])]";
}

class ModelMaterialSlotFollow : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Workspace = fs::temp_directory_path() / ("ge-model-material-slots-" + GUID::Generate().ToCompactString());
        fs::create_directories(m_Workspace / "Assets");
        m_PreviousDirectory = fs::current_path();
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        // Initialized after the engine, so it subscribes to the asset events.
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
        EngineCore::GetInstance().Shutdown();
        fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    // Writes the tree model and a Stone material into the workspace and registers both.
    void WriteTreeAndStone()
    {
        m_TreePath = m_Workspace / "Assets" / "tree.gltf";
        const fs::path stonePath = m_Workspace / "Assets" / "Stone.material";
        std::ofstream(m_TreePath, std::ios::binary) << kTreeGltf;
        WriteTreeBuffer(m_Workspace / "Assets" / "tree.bin");
        std::ofstream(stonePath, std::ios::binary) << kStoneMaterial;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        m_Tree = assets.ResolveAssetGuid(m_TreePath);
        m_Stone = assets.ResolveAssetGuid(stonePath);
        ASSERT_FALSE(m_Tree.IsNull());
        ASSERT_FALSE(m_Stone.IsNull());
    }

    GUID FollowMaterialOf(const GUID& model, uint32 submesh) const
    {
        const auto* entry = m_Services->GetMeshGPURegistry().FindByKey(Rendering::MeshGPUKey{model, submesh});
        return entry ? entry->FollowMaterial : GUID::Null();
    }

    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
    fs::path m_TreePath;
    GUID m_Tree;
    GUID m_Stone;
    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
};

} // namespace

TEST_F(ModelMaterialSlotFollow, TheSlotTableReachesFollowingPartsAndAReloadReadsItAgain)
{
    WriteTreeAndStone();
    if (HasFatalFailure())
        return;
    const fs::path& treePath = m_TreePath;
    const GUID& tree = m_Tree;
    const GUID& stone = m_Stone;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(treePath, kModelMaterialSlotsMetaKey, SlotTable("Bark", 0, stone)));

    SharedPtr<Asset> model = assets.LoadAssetAsync(tree).get();
    ASSERT_NE(model, nullptr);
    ASSERT_TRUE(RegisterLoadedModelRenderResources(*m_Services, tree, *model));
    EXPECT_EQ(FollowMaterialOf(tree, 0), stone) << "the Bark slot draws its assigned material";
    EXPECT_EQ(FollowMaterialOf(tree, 1), ModelMaterialBridge::DeriveMaterialGuid(tree, 1))
        << "the Leaves slot keeps the file's material";

    // The key moves the assignment to Leaves; the model's reload builds the state again from it.
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(treePath, kModelMaterialSlotsMetaKey, SlotTable("Leaves", 1, stone)));
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvent{AssetEventType::AssetReloaded, tree, AssetType::Model, treePath.string()});
    m_Services->BeginWorldDrawFrame();
    EXPECT_EQ(FollowMaterialOf(tree, 0), ModelMaterialBridge::DeriveMaterialGuid(tree, 0));
    EXPECT_EQ(FollowMaterialOf(tree, 1), stone);
}

namespace
{

std::size_t CountLinesWith(const std::vector<std::string>& lines, std::string_view text)
{
    std::size_t count = 0;
    for (const std::string& line : lines)
        count += line.find(text) != std::string::npos ? 1u : 0u;
    return count;
}

} // namespace

// An entry that names an asset that is not a material, and one that names no asset, are dropped, each with
// its warning; the slots use the file's materials.
TEST_F(ModelMaterialSlotFollow, AnEntryThatNamesNoMaterialIsDroppedWithItsWarning)
{
    WriteTreeAndStone();
    if (HasFatalFailure())
        return;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::string table = "[(\"Bark\", 0, [guid=\"" + m_Tree.ToString() + "\"]), (\"Leaves\", 1, [guid=\"" +
                              GUID::Generate().ToString() + "\"])]";
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(m_TreePath, kModelMaterialSlotsMetaKey, table));

    std::vector<std::string> warnings;
    std::vector<ModelMaterialSlotAssignment> loaded;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        loaded = LoadModelMaterialSlots(assets.GetRegistry(), m_TreePath);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(loaded.empty()) << "neither entry names a material asset";
    EXPECT_EQ(CountLinesWith(warnings, "slot 'Bark' in assets.model.materialSlots names an asset that is not"),
              1u);
    EXPECT_EQ(CountLinesWith(warnings, "slot 'Leaves' in assets.model.materialSlots names no material asset"), 1u);
}

// A value that does not parse gives no entry and a warning that names the key and where it is.
TEST_F(ModelMaterialSlotFollow, AValueThatCannotBeReadLogsItsFix)
{
    WriteTreeAndStone();
    if (HasFatalFailure())
        return;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(m_TreePath, kModelMaterialSlotsMetaKey, "Bark = Stone"));

    std::vector<std::string> warnings;
    std::vector<ModelMaterialSlotAssignment> loaded;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        loaded = LoadModelMaterialSlots(assets.GetRegistry(), m_TreePath);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(loaded.empty());
    EXPECT_EQ(CountLinesWith(warnings, "the value of assets.model.materialSlots cannot be read"), 1u);
}

// The material state is built once per load: more registrations of the loaded model read no key and log
// no warning again.
TEST_F(ModelMaterialSlotFollow, RegistrationsOfOneLoadLogEachWarningOnce)
{
    WriteTreeAndStone();
    if (HasFatalFailure())
        return;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(
        assets.GetRegistry().SetMetaValue(m_TreePath, kModelMaterialSlotsMetaKey, SlotTable("Trunk", 0, m_Stone)));
    SharedPtr<Asset> model = assets.LoadAssetAsync(m_Tree).get();
    ASSERT_NE(model, nullptr);

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        for (int registration = 0; registration < 3; ++registration)
            ASSERT_TRUE(RegisterLoadedModelRenderResources(*m_Services, m_Tree, *model));
        Logger::Log::Flush();
    }
    EXPECT_EQ(CountLinesWith(warnings, "slot 'Trunk' in assets.model.materialSlots is not in the model file"), 1u);
}
