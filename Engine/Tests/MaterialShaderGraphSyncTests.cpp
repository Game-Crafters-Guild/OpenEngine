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
        EXPECT_TRUE(compiler.SyncMaterialDocumentsFromShaderGraph(graphPath, &noProperties).empty());
        Logger::Log::Flush();
    }

    EXPECT_EQ(ReadBytes(materialPath), refused);
    EXPECT_TRUE(LogHasLineWith(log, "Glass.material", "'properties.enableTransmission' is a string"))
        << log.size() << " warning lines";
}
