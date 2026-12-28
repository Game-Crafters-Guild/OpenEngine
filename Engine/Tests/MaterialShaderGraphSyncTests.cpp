#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "EngineLogCapture.h"
#include "Rendering/ShaderGraph/SgTypes.h"
#include "TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{

std::string ReadBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteBytes(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream(path, std::ios::binary) << text;
}

bool LogHasLineWith(const std::vector<std::string>& log, const std::string& first, const std::string& second)
{
    return std::any_of(log.begin(), log.end(), [&first, &second](const std::string& line) {
        return line.find(first) != std::string::npos && line.find(second) != std::string::npos;
    });
}

// Stands for the writer of the editor, which changes only the members that the edit changed.
bool WriteWholeDocument(const MaterialAsset& material, const MaterialDocument& edited)
{
    WriteBytes(material.GetPath(), SerializeMaterialDocument(edited).dump(2));
    return true;
}

} // namespace

// A shader graph save writes its values into each material that uses the graph. A material whose
// file does not load keeps that file as it is, and the log names the file and the reason.
TEST(MaterialShaderGraphSync, AGraphSaveLeavesTheFileOfAMaterialThatDoesNotLoad)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge-material-graph-sync"));
    const std::filesystem::path graphPath = root.Path() / "Surface.graph";
    const std::filesystem::path materialPath = root.Path() / "Glass.material";
    WriteBytes(graphPath, "{}");
    WriteBytes(materialPath, R"({"schemaVersion": 3, "lightingModel": "StandardPBR", "surfaceGraph": "Surface.graph",)"
                             R"( "properties": {"roughness": 0.5}})");

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root.Path()));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(materialPath));
    const GUID guid = assets.GetRegistry().GetAssetGUID(materialPath);
    const auto material = MakeShared<MaterialAsset>(guid, materialPath);
    ASSERT_TRUE(material->Load());
    assets.RegisterLoadedAsset(guid, material);

    const std::string refused = R"({"schemaVersion": 3, "lightingModel": "StandardPBR", "surfaceGraph": "Surface.graph",)"
                                R"( "properties": {"roughness": 0.5, "enableTransmission": "true"}})";
    WriteBytes(materialPath, refused);
    ASSERT_EQ(material->Reload(), ReloadOutcome::Failed);

    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        Engine::Renderer::MaterialCompiler compiler(assets);
        const std::vector<ShaderGraph::SgGraphProperty> noProperties;
        EXPECT_TRUE(compiler.SyncMaterialDocumentsFromShaderGraph(graphPath, &WriteWholeDocument, &noProperties).empty());
        Logger::Log::Flush();
    }

    EXPECT_EQ(ReadBytes(materialPath), refused);
    EXPECT_TRUE(LogHasLineWith(log, "Glass.material", "'properties.enableTransmission' is a string"))
        << log.size() << " warning lines";
}

namespace
{

// A project with a graph and one material on it: one texture by GUID, one by a path with a file, one by a path
// without a file.
class MaterialGraphSaveTextures : public testing::Test
{
  protected:
    void SetUp() override
    {
        WriteBytes(m_Graph, "{}");
        WriteBytes(m_Root.Path() / "bark.png", "a picture");
        WriteBytes(m_File, m_Authored);
        ASSERT_TRUE(m_Assets.Initialize(m_Root.Path()));
        ASSERT_TRUE(m_Assets.GetRegistry().RegisterAsset(m_File));
        m_Guid = m_Assets.GetRegistry().GetAssetGUID(m_File);
        m_Material = MakeShared<MaterialAsset>(m_Guid, m_File);
        m_Assets.RegisterLoadedAsset(m_Guid, m_Material);
        ASSERT_EQ(m_Assets.ReloadAssetNow(m_Guid), ReloadOutcome::Reloaded);
    }

    std::vector<GUID> SaveGraph(const std::vector<ShaderGraph::SgGraphProperty>& properties)
    {
        return Engine::Renderer::MaterialCompiler(m_Assets).SyncMaterialDocumentsFromShaderGraph(
            m_Graph, &WriteWholeDocument, &properties);
    }

    TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge-material-graph-textures")};
    std::filesystem::path m_Graph = m_Root.Path() / "Surface.graph";
    std::filesystem::path m_File = m_Root.Path() / "Bark.material";
    std::string m_Leaf = GUID::Generate().ToString();
    std::string m_Authored = R"({ "schemaVersion": 3, "lightingModel": "StandardPBR", "surfaceGraph": "Surface.graph",
  "properties": { "roughness": 0.5 },
  "textures": { "albedoMap": { "path": "bark.png" }, "normalMap": { "path": "lost.png" }, "emissiveMap": ")" +
                             m_Leaf + "\" }\n}\n";
    AssetManager m_Assets;
    GUID m_Guid;
    SharedPtr<MaterialAsset> m_Material;
};

} // namespace

TEST_F(MaterialGraphSaveTextures, AGraphSaveThatChangesNoValueLeavesTheFileByteForByte)
{
    EXPECT_EQ(SaveGraph({}), std::vector<GUID>{m_Guid}) << "the renderer takes the document of each material again";
    EXPECT_EQ(ReadBytes(m_File), m_Authored);
}

TEST_F(MaterialGraphSaveTextures, AGraphSaveThatChangesAValueKeepsEveryTexture)
{
    ShaderGraph::SgGraphProperty roughness;
    roughness.Name = "Roughness";
    roughness.Type = "float";
    roughness.DefaultValue = "0.25";
    roughness.IsPublic = true;
    ASSERT_EQ(SaveGraph({roughness}), std::vector<GUID>{m_Guid});

    const std::string bark = m_Assets.GetRegistry().GetAssetGUID(m_Root.Path() / "bark.png").ToString();
    const nlohmann::json saved = nlohmann::json::parse(ReadBytes(m_File));
    EXPECT_FLOAT_EQ(saved.at("properties").at("roughness").get<float>(), 0.25f);
    EXPECT_EQ(saved.at("textures"), nlohmann::json({{"albedoMap", {{"guid", bark}, {"path", "bark.png"}}},
                                                    {"normalMap", {{"path", "lost.png"}}},
                                                    {"emissiveMap", m_Leaf}}));
    EXPECT_EQ(m_Material->GetDocument().textures.at("albedoMap"), bark) << "the reload after the save lost the texture";
    EXPECT_EQ(m_Material->GetDocument().textures.at("normalMap"), "lost.png");
}

// The loaded material still has the values from before the merge, so only the file tells that it is not whole.
TEST_F(MaterialGraphSaveTextures, AGraphSaveNamesAMaterialWithTheMarksOfAMerge)
{
    ShaderGraph::SgGraphProperty roughness;
    roughness.Name = "Roughness";
    roughness.Type = "float";
    roughness.DefaultValue = "0.25";
    roughness.IsPublic = true;
    const std::string merged = "<<<<<<< HEAD\n" + m_Authored + "=======\n" + m_Authored + ">>>>>>> theirs\n";
    WriteBytes(m_File, merged);
    const std::filesystem::path other = m_Root.Path() / "Stone.material";
    WriteBytes(other, "<<<<<<< HEAD\n{ \"surfaceGraph\": \"Another.graph\" }\n");
    ASSERT_TRUE(m_Assets.GetRegistry().RegisterAsset(other));

    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        EXPECT_TRUE(SaveGraph({roughness}).empty());
        Logger::Log::Flush();
    }

    EXPECT_EQ(ReadBytes(m_File), merged);
    EXPECT_TRUE(LogHasLineWith(log, "Bark.material", "Fix the file, then save the graph again."));
    EXPECT_FALSE(LogHasLineWith(log, "Stone.material", "")) << "it is on another graph";
}

TEST_F(MaterialGraphSaveTextures, AGraphSaveStepsOverAFileWhoseReferenceIsNoText)
{
    WriteBytes(m_File, R"({ "schemaVersion": 3, "surfaceGraph": 5 })");
    EXPECT_NO_THROW(EXPECT_TRUE(SaveGraph({}).empty()));
    WriteBytes(m_File, "[]");
    EXPECT_NO_THROW(EXPECT_TRUE(SaveGraph({}).empty()));
}
