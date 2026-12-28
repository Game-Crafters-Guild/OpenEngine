// The render pipelines an export ships. The export resolves one pipeline from the build
// settings (ResolveBuildGlobalRenderPipeline: the assigned one, else the pipeline the editor
// renders the project with, else ForwardPlus) and the collector ships it and no other: the
// engine pipelines the build tree stages and the project pipelines nothing assigns stay out.
// The editor's own pipeline setting is normalized against the asset roots before it is used
// (NormalizeConfiguredRenderPipelinePath). The Build Settings page offers the pipelines of the asset roots
// (CollectBuildRenderPipelineOptions) and selects the entry whose value the build settings resolve.
//
// Its own process: the resolver reads the build settings of EngineCore's workspace root, so
// each test points that process-wide root at a temporary project.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Editor/Settings/BuildRenderPipelineSettings.h"
#include "Editor/Settings/Render/RenderPipelineSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/AssetCollector.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

constexpr const char* kEmptyPipeline = R"({ "schemaVersion": 2, "pipelineName": "Pipeline", "passes": [] })";

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

std::vector<std::string> RenderGraphOutputPaths(const AssetManifest& manifest)
{
    std::vector<std::string> paths;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.outputPath.extension() == ".rendergraph")
            paths.push_back(entry.outputPath.generic_string());
    }
    return paths;
}

// A project with no build settings, its startup scene and two pipelines, and an editor mount
// that holds the engine's three pipelines.
class BuildRenderPipelineExport : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        for (const char* engineName : {"ForwardPlus", "ForwardPlus_DebugOverlay", "Sample_PostStack"})
            WriteTextFile(m_EditorAssets / "RenderPipelines" / (std::string(engineName) + ".rendergraph"),
                          kEmptyPipeline);
        WriteTextFile(m_ProjectAssets / "RenderPipelines" / "Custom.rendergraph", kEmptyPipeline);
        WriteTextFile(m_ProjectAssets / "RenderPipelines" / "Unused.rendergraph", kEmptyPipeline);
        WriteTextFile(m_ProjectAssets / "Scenes" / "Main.scene",
                      "[scene name=\"Main\"]\n\n[entity id=\"e1\"]\nTransform.position = 0,0,0\n");

        EngineCore::GetInstance().SetWorkspaceRoot(m_ProjectRoot);

        ASSERT_TRUE(m_AssetManager.Initialize(m_ProjectAssets, nullptr, m_ProjectRoot / "AssetDatabase.assetdb",
                                              m_ProjectRoot / ".Cache" / "AssetDatabase"));
        AssetSourceDesc editorSource{};
        editorSource.Alias = std::string(kAssetSourceAliasEditor);
        editorSource.Root = m_EditorAssets;
        editorSource.RegisterFileWatcher = false;
        ASSERT_TRUE(m_AssetManager.RegisterSource(editorSource));
        m_AssetManager.WaitForStartupScan(std::string(kAssetSourceAliasEditor));
        m_AssetManager.WaitForStartupScan();
    }

    void TearDown() override { m_AssetManager.Shutdown(); }

    // AssetCollector::CollectGameContent's order: the startup scene's walk, then the pipeline the
    // export resolved from the build settings.
    AssetManifest CollectExport()
    {
        AssetCollector collector(m_AssetManager);
        AssetManifest manifest = collector.CollectFromScenes({"Scenes/Main.scene"});
        EXPECT_FALSE(manifest.entries.empty()) << "the startup scene did not ship";
        EXPECT_TRUE(collector.CollectRenderPipeline(ResolveBuildGlobalRenderPipeline(), manifest));
        return manifest;
    }

    GUID GuidOf(const fs::path& file) { return m_AssetManager.GetRegistry().GetAssetGUID(file); }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_build_pipeline_export")};
    const fs::path m_ProjectRoot = m_Root.Path() / "project";
    const fs::path m_ProjectAssets = m_ProjectRoot / "Assets";
    const fs::path m_EditorAssets = m_Root.Path() / "editor" / "Assets";
    AssetManager m_AssetManager;
};

} // namespace

TEST_F(BuildRenderPipelineExport, ACustomPipelineAssignedShipsNoOtherRenderGraph)
{
    SaveBuildGlobalRenderPipeline("RenderPipelines/Custom.rendergraph");

    const AssetManifest manifest = CollectExport();
    EXPECT_EQ(RenderGraphOutputPaths(manifest),
              std::vector<std::string>{"Assets/RenderPipelines/Custom.rendergraph"});
    const AssetManifestEntry* entry =
        manifest.FindByGuid(GuidOf(m_ProjectAssets / "RenderPipelines" / "Custom.rendergraph"));
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->sourceAlias, std::string(kAssetSourceAliasProject));
}

TEST_F(BuildRenderPipelineExport, NoPipelineAssignedShipsOnlyForwardPlus)
{
    const AssetManifest manifest = CollectExport();
    EXPECT_EQ(RenderGraphOutputPaths(manifest),
              std::vector<std::string>{"Assets/RenderPipelines/ForwardPlus.rendergraph"});
    const AssetManifestEntry* entry =
        manifest.FindByGuid(GuidOf(m_EditorAssets / "RenderPipelines" / "ForwardPlus.rendergraph"));
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->sourceAlias, std::string(kAssetSourceAliasEditor));
}

TEST_F(BuildRenderPipelineExport, AnEditorPipelineSettingLosesALeadingAssetsFolderOnly)
{
    bool migrated = false;
    const fs::path prefixed = Editor::NormalizeConfiguredRenderPipelinePath(
        "Assets/RenderPipelines/Custom.rendergraph", m_AssetManager, migrated);
    EXPECT_EQ(prefixed.generic_string(), "RenderPipelines/Custom.rendergraph");
    EXPECT_TRUE(migrated);

    const fs::path nested =
        Editor::NormalizeConfiguredRenderPipelinePath("Packs/Assets/Custom.rendergraph", m_AssetManager, migrated);
    EXPECT_EQ(nested.generic_string(), "Packs/Assets/Custom.rendergraph");
    EXPECT_FALSE(migrated);
}

TEST_F(BuildRenderPipelineExport, ARelativeEditorPipelineSettingThatClimbsOutOfTheAssetsIsRefused)
{
    bool migrated = true;
    EXPECT_TRUE(
        Editor::NormalizeConfiguredRenderPipelinePath("../Outside.rendergraph", m_AssetManager, migrated).empty());
    EXPECT_FALSE(migrated);

    const fs::path inside =
        Editor::NormalizeConfiguredRenderPipelinePath("RenderPipelines/Custom.rendergraph", m_AssetManager, migrated);
    EXPECT_EQ(inside.generic_string(), "RenderPipelines/Custom.rendergraph");
}

TEST_F(BuildRenderPipelineExport, AnAbsoluteEditorPipelineSettingOutsideEveryAssetRootIsRefused)
{
    bool migrated = false;
    const fs::path inside = Editor::NormalizeConfiguredRenderPipelinePath(
        m_ProjectAssets / "RenderPipelines" / "Custom.rendergraph", m_AssetManager, migrated);
    EXPECT_EQ(inside.generic_string(), "RenderPipelines/Custom.rendergraph");
    EXPECT_TRUE(migrated);

    EXPECT_TRUE(Editor::NormalizeConfiguredRenderPipelinePath(m_Root.Path() / "elsewhere" / "Loose.rendergraph",
                                                              m_AssetManager, migrated)
                    .empty());
}

// No single-byte Windows code page holds these letters together (Greek, Hebrew and an accent as a sign of its own).
TEST_F(BuildRenderPipelineExport, AnAbsoluteEditorPipelineSettingKeepsEachLetterOfItsName)
{
    const std::string relative = "RenderPipelines/\xCE\xA9\xD7\x90/Cafe\xCC\x81.rendergraph";
    bool migrated = false;
    const fs::path inside = Editor::NormalizeConfiguredRenderPipelinePath(m_ProjectAssets / PathFromUtf8(relative),
                                                                          m_AssetManager, migrated);
    EXPECT_EQ(PathToUtf8(inside), relative);
    EXPECT_TRUE(migrated);
}

TEST_F(BuildRenderPipelineExport, AnAbsoluteEditorPipelineSettingThatIsAnAssetRootItselfIsRefused)
{
    bool migrated = false;
    EXPECT_TRUE(Editor::NormalizeConfiguredRenderPipelinePath(m_ProjectAssets, m_AssetManager, migrated).empty());
}

TEST_F(BuildRenderPipelineExport, TheActivePipelineSettingIsWrittenAsTheGivenPathInGenericForm)
{
    Editor::SettingsStore store = Editor::OpenProjectSettings(m_ProjectRoot);
    (void)store.Load();
    ASSERT_TRUE(Editor::PersistActiveRenderPipelinePathToProjectSettings(
        store, fs::path("RenderPipelines") / "Custom.rendergraph", "test"));

    Editor::SettingsStore reread = Editor::OpenProjectSettings(m_ProjectRoot);
    ASSERT_TRUE(reread.Load());
    EXPECT_EQ(reread.Json()["rendering"]["activeRenderPipeline"], "RenderPipelines/Custom.rendergraph");
}

// A build takes the Editor's pipeline in a folder named "Café" as UTF-8 text, which the export and the Player read.
// The code page spells this name. This test is red only on a machine whose code page is not UTF-8.
TEST_F(BuildRenderPipelineExport, ABuildTakesAnEditorPipelineInAFolderTheCodePageSpellsAsUtf8)
{
    // The Editor's pipeline setting reads through the engine's AssetManager, which no other test here starts.
    EngineCore& engine = EngineCore::GetInstance();
    ApplicationConfig config{};
    config.AssetDirectory = m_ProjectAssets;
    config.WorkspaceDirectory = m_ProjectRoot;
    ASSERT_TRUE(engine.Initialize(config));
    engine.SetWorkspaceRoot(m_ProjectRoot);

    const std::string relative = "Caf\xC3\xA9/Custom.rendergraph";
    WriteTextFile(m_ProjectAssets / PathFromUtf8(relative), kEmptyPipeline);
    Editor::SettingsStore store = Editor::OpenProjectSettings(m_ProjectRoot);
    (void)store.Load();
    ASSERT_TRUE(Editor::PersistActiveRenderPipelinePathToProjectSettings(store, PathFromUtf8(relative), "test"));

    const std::string resolved = ResolveBuildGlobalRenderPipeline();
    engine.Shutdown();
    EXPECT_EQ(resolved, relative);
}

// The Build Settings page selects the Editor's pipeline "Forward Café" in a folder named "Café": its entry has the
// value that the build settings resolve and the file's name as its label (both UTF-8 text), and no "(missing)" entry
// is added. This test is red only on a machine whose code page is not UTF-8.
TEST_F(BuildRenderPipelineExport, TheBuildSettingsPageSelectsAnEditorPipelineInAFolderTheCodePageSpells)
{
    const std::string relative = "Caf\xC3\xA9/Forward Caf\xC3\xA9.rendergraph";
    WriteTextFile(m_ProjectAssets / PathFromUtf8(relative), kEmptyPipeline);

    // The page lists the pipelines of the engine's AssetManager, which scans the project at start.
    EngineCore& engine = EngineCore::GetInstance();
    ApplicationConfig config{};
    config.AssetDirectory = m_ProjectAssets;
    config.WorkspaceDirectory = m_ProjectRoot;
    ASSERT_TRUE(engine.Initialize(config));
    engine.SetWorkspaceRoot(m_ProjectRoot);
    engine.GetAssetManager().WaitForStartupScan();

    Editor::SettingsStore store = Editor::OpenProjectSettings(m_ProjectRoot);
    (void)store.Load();
    ASSERT_TRUE(Editor::PersistActiveRenderPipelinePathToProjectSettings(store, PathFromUtf8(relative), "test"));

    const std::string selected = ResolveBuildGlobalRenderPipeline();
    const auto options = CollectBuildRenderPipelineOptions(engine.GetAssetManager(), selected);
    engine.Shutdown();

    EXPECT_EQ(selected, relative);
    std::vector<std::string> labelsOfSelected;
    for (const Editor::SettingsFieldDescriptor::DropdownField::Option& option : options)
    {
        if (option.Value == selected)
            labelsOfSelected.push_back(option.Label);
    }
    EXPECT_EQ(labelsOfSelected, std::vector<std::string>{"Forward Caf\xC3\xA9"});
}
