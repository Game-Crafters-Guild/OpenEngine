// The Inspector's asset pickers list the project's assets and the content the engine ships in the
// editor's mount (its surface shaders, materials, ocean presets and textures), never the editor's
// interface files: a texture slot lists the engine's textures, not the editor's icons.

#include <gtest/gtest.h>

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSearchProvider.h"
#include "Assets/EditorAssetRegistrations.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "../TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

void WriteFile(const std::filesystem::path& path, const std::string& content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << path.string();
    out << content;
}

class AssetPickerMount : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_asset_picker_mount");
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
        const std::filesystem::path project = m_Root / "Project" / "Assets";
        const std::filesystem::path editor = m_Root / "Editor" / "Assets";
        WriteFile(project / "Textures" / "brick_albedo.png", "DUMMY");
        // The editor's interface files.
        WriteFile(editor / "Icons" / "2d.svg", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>");
        WriteFile(editor / "Icons" / "TitleBarLogo.png", "DUMMY");
        // The content the engine ships in the same mount.
        WriteFile(editor / "Textures" / "Bloom" / "lensDirt1.png", "DUMMY");
        WriteFile(editor / "Shaders" / "Surfaces" / "standard_pbr.glsl", "void main() {}");
        WriteFile(editor / "Materials" / "GroundGrid.material", "{}");
        WriteFile(editor / "Examples" / "Ocean" / "lagoon.oceanpreset", "{}");

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        ASSERT_TRUE(m_Registry.Initialize(project, m_Pool.get()));
        (void)m_Registry.ScanDirectoryAsync(project, true).get();
        ASSERT_TRUE(m_Registry.RegisterSource(MakeEditorAssetSource(editor)));
        m_Registry.WaitForStartupScan(kAssetSourceAliasEditor);

        // Instrument check: each editor file is in the registry with the type its picker asks for,
        // or the assertions below pass for the wrong reason.
        ExpectType(editor / "Icons" / "2d.svg", AssetType::Texture);
        ExpectType(editor / "Textures" / "Bloom" / "lensDirt1.png", AssetType::Texture);
        ExpectType(editor / "Shaders" / "Surfaces" / "standard_pbr.glsl", AssetType::Shader);
        ExpectType(editor / "Materials" / "GroundGrid.material", AssetType::Material);
        ExpectType(editor / "Examples" / "Ocean" / "lagoon.oceanpreset", AssetType::OceanPreset);
    }

    void TearDown() override
    {
        m_Registry.Shutdown();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    void ExpectType(const std::filesystem::path& path, AssetType type)
    {
        AssetMetadata meta{};
        ASSERT_TRUE(m_Registry.TryGetAssetMetadata(path, meta)) << path.string();
        ASSERT_EQ(meta.Type, type) << path.string();
    }

    // The labels the picker for `type` lists with an empty query.
    std::vector<std::string> Listed(AssetType type)
    {
        AssetSearchProvider provider(&m_Registry);
        provider.SetTypeFilter({type});
        std::vector<std::string> labels;
        provider.BeginSearch("", [&labels](std::vector<SearchResultItem> batch, bool) {
            for (const SearchResultItem& item : batch)
                labels.push_back(item.Label);
        });
        return labels;
    }

    static bool Holds(const std::vector<std::string>& labels, const std::string& label)
    {
        return std::find(labels.begin(), labels.end(), label) != labels.end();
    }

    std::filesystem::path m_Root;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    AssetRegistry m_Registry;
};

// A material's texture slot asks for {Texture}, as MaterialInspector does.
TEST_F(AssetPickerMount, ATexturePickerListsTheEnginesTexturesAndNoEditorIcon)
{
    const std::vector<std::string> labels = Listed(AssetType::Texture);
    EXPECT_TRUE(Holds(labels, "brick_albedo"));
    EXPECT_TRUE(Holds(labels, "lensDirt1")) << "a texture the engine ships is not listed";
    EXPECT_FALSE(Holds(labels, "2d")) << "an editor icon is listed in a project picker";
    EXPECT_FALSE(Holds(labels, "TitleBarLogo")) << "an editor image is listed in a project picker";
}

// A material's Surface Shader field asks for {Shader}.
TEST_F(AssetPickerMount, AShaderPickerListsTheEnginesSurfaceShaders)
{
    EXPECT_TRUE(Holds(Listed(AssetType::Shader), "standard_pbr"));
}

// A MeshRenderer's material slot asks for {Material}.
TEST_F(AssetPickerMount, AMaterialPickerListsTheEnginesMaterials)
{
    EXPECT_TRUE(Holds(Listed(AssetType::Material), "GroundGrid"));
}

// The Ocean's Preset field asks for {OceanPreset}.
TEST_F(AssetPickerMount, AnOceanPresetPickerListsTheShippedPresets)
{
    EXPECT_TRUE(Holds(Listed(AssetType::OceanPreset), "lagoon"));
}

} // namespace
