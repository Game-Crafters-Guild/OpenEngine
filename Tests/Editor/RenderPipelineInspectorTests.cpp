#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "InspectorRegistry.h"
#include "Inspectors/RenderPipelineInspector.h"

#include "Assets/RenderPipelineAsset.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "FileSystem/SharedFileRead.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include "TestTempDir.h"
#include "UIElementSearch.h"

using namespace GameEngine;

namespace
{
static void WriteTextFile(const std::filesystem::path& p, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary);
    ASSERT_TRUE(out.is_open()) << p.string();
    out << text;
}

// Builds the registered render pipeline inspector for `pipe` under `root`.
void BuildInspector(RenderPipelineAsset& pipe, UIElement& root, Editor::UndoRedoService* undo = nullptr)
{
    RegisterRenderPipelineInspector();
    InspectorFn* fn = InspectorRegistry::Get().TryGetAssetInspector(AssetType::RenderPipeline);
    ASSERT_NE(fn, nullptr);
    InspectorContext context{};
    context.Parent = &root;
    context.Object = &pipe;
    context.Undo = undo;
    (*fn)(context);
}

// Changes `toggle` as a click does: inside the event dispatch, so the rebuild of the inspector waits until the toggle
// has returned.
void SwitchInADispatch(Toggle& toggle, bool isOn)
{
    UIElement::SetInEventDispatch(true);
    toggle.SetValue(isOn);
    UIElement::SetInEventDispatch(false);
}

// Stops a running engine for one test so TryGetAssetManager() returns null in
// whole-suite runs too, and restarts the default editor engine on exit if needed.
class ScopedWithoutAssetManager
{
  public:
    ScopedWithoutAssetManager()
    {
        EngineCore& engine = EngineCore::GetInstance();
        m_WasInitialized = engine.IsInitialized();
        if (m_WasInitialized)
            engine.Shutdown();
    }

    ~ScopedWithoutAssetManager()
    {
        if (!m_WasInitialized)
            return;
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        EXPECT_TRUE(EngineCore::GetInstance().Initialize(config));
    }

    ScopedWithoutAssetManager(const ScopedWithoutAssetManager&) = delete;
    ScopedWithoutAssetManager& operator=(const ScopedWithoutAssetManager&) = delete;

  private:
    bool m_WasInitialized = false;
};
} // namespace

TEST(RenderPipelineInspector, BuildsUiForComputeAndFullscreenPasses)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "TestPipe.rendergraph";

    const std::string json = R"JSON(
{
  "schemaVersion": 2,
  "pipelineName": "TestPipe",
  "resources": {
    "ClusterParams": {
      "kind": "Buffer",
      "scope": "PerView",
      "memoryUsage": "Upload",
      "usage": ["ConstantBuffer"],
      "flags": ["PersistentlyMapped"],
      "size": {
        "bytes": 16,
        "expression": "clustersX * depthSlices * 4",
        "variables": {
          "clustersX": "ceil(renderWidth / 16)",
          "depthSlices": 24
        }
      }
    },
    "ClusterDebug": {
      "kind": "Texture",
      "scope": "PerView",
      "format": "RGBA8_UNORM",
      "usage": ["RenderTarget", "ShaderResource"],
      "extent": { "scale": [0.5, 0.5] }
    }
  },
  "passes": [
    {
      "id": "Cull",
      "type": "ComputeShader",
      "enabled": true,
      "shaderPkg": "",
      "dispatch": { "x": "ceil(renderWidth / 16)", "y": "ceil(renderHeight / 16)", "z": 1 },
      "inputs": { "DepthTex": "View.Depth" },
      "inputUsages": { "DepthTex": "DepthRead" },
      "buffers": { "ClusterParams": "ClusterParams" },
      "bufferUsages": { "ClusterParams": "Sampled" }
    },
    {
      "id": "Overlay",
      "type": "FullscreenShader",
      "enabled": true,
      "shaderPkg": "",
      "alphaBlend": true,
      "output": "View.Resolve",
      "inputs": { "ColorIn": "View.Color" },
      "buffers": { "ClusterParams": "ClusterParams" },
      "bufferUsages": { "ClusterParams": "StorageRead" }
    }
  ],
  "outputs": { "FinalColor": "View.Resolve" }
}
)JSON";

    WriteTextFile(pipePath, json);

    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_TRUE(pipe.Load());
    ASSERT_TRUE(pipe.GetErrors().empty());

    UIElement root("div");
    // Must not crash.
    BuildInspector(pipe, root);

    // Basic sanity: inspector added content.
    EXPECT_GT(root.GetChildren().size(), 0u);

    // Verify a few key controls exist (IDs are set in the inspector implementation).
    EXPECT_NE(root.FindById("rp-pass-0-type"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-dispatch-x"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-inputs-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-1-type"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-1-alphaBlend"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-1-output"_sid), nullptr);

    // Verify resource editor controls exist.
    EXPECT_NE(root.FindById("rp-res-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-kind"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-scope"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-bytes"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-memoryUsage"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-usage-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-flags-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-vars-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-var-clustersX-key"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-var-clustersX-type"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-var-clustersX-string"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterParams-size-var-depthSlices-number"_sid), nullptr);

    EXPECT_NE(root.FindById("rp-res-ClusterDebug-kind"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterDebug-format"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterDebug-usage-add"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterDebug-extent-mode"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterDebug-extent-scale-x"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-res-ClusterDebug-extent-scale-y"_sid), nullptr);
}

// A push constant named "pad", or "pad" and a digit, is padding and gets no row. Every other name gets
// one, a name with a byte over 127 after "pad" too.
TEST(RenderPipelineInspector, OnlyPadOrPadAndADigitIsTakenForPadding)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "Padding.rendergraph";
    WriteTextFile(pipePath, R"JSON({ "schemaVersion": 2, "pipelineName": "Padding", "passes": [
        { "id": "Blit", "type": "FullscreenShader", "shaderPkg": "",
          "pushConstants": { "pad": 0.0, "pad0": 0.0, "pad12": 0.0, "padding": 1.0, "Pad": 1.0, "pa": 1.0,
                             "xpad0": 1.0, "padé": 1.0 } } ] })JSON");
    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_TRUE(pipe.Load());

    UIElement root("div");
    BuildInspector(pipe, root);

    EXPECT_EQ(root.FindById("rp-pass-0-pc-pad"_sid), nullptr);
    EXPECT_EQ(root.FindById("rp-pass-0-pc-pad0"_sid), nullptr);
    EXPECT_EQ(root.FindById("rp-pass-0-pc-pad12"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-pc-padding"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-pc-Pad"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-pc-pa"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-pc-xpad0"_sid), nullptr);
    EXPECT_NE(root.FindById("rp-pass-0-pc-pad\xC3\xA9"_sid), nullptr);
}

// An element id keeps the ASCII letters and digits and '_', '-' and '.' of a resource's name; every other
// byte, a byte over 127 too, becomes '_'.
TEST(RenderPipelineInspector, AResourceIdKeepsOnlyAsciiLettersDigitsAndThreeMarks)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "Ids.rendergraph";
    WriteTextFile(pipePath, R"JSON({ "schemaVersion": 2, "pipelineName": "Ids", "passes": [],
        "resources": { "Mé Res_a-b.v2": { "kind": "Buffer", "scope": "PerView", "size": { "bytes": 16 } } } })JSON");
    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_TRUE(pipe.Load());

    UIElement root("div");
    BuildInspector(pipe, root);

    EXPECT_NE(root.FindById("rp-res-M___Res_a-b.v2-kind"_sid), nullptr);
}

// The inspector remembers which foldouts the user opened, so a rebuild after an edit shows them open.
TEST(RenderPipelineInspector, AFoldoutTheUserOpenedStaysOpenWhenTheInspectorIsBuiltAgain)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "Foldouts.rendergraph";
    WriteTextFile(pipePath, R"JSON({ "schemaVersion": 2, "pipelineName": "Foldouts", "passes": [] })JSON");
    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_TRUE(pipe.Load());

    {
        UIElement root("div");
        BuildInspector(pipe, root);
        auto* resources = dynamic_cast<Foldout*>(root.FindById("rp-foldout-resources"_sid));
        ASSERT_NE(resources, nullptr);
        ASSERT_FALSE(resources->IsExpanded());
        resources->SetExpanded(true);
    }

    UIElement rebuilt("div");
    BuildInspector(pipe, rebuilt);
    auto* resources = dynamic_cast<Foldout*>(rebuilt.FindById("rp-foldout-resources"_sid));
    ASSERT_NE(resources, nullptr);
    EXPECT_TRUE(resources->IsExpanded());
}

// A merge leaves its conflict markers in the file, and the editor reloads it. The open rows still hold the pipeline as
// it was, and neither they nor Undo write it over the merge.
TEST(RenderPipelineInspector, AnEditAndAnUndoAfterAFailedReloadKeepTheFile)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "Merged.rendergraph";
    WriteTextFile(pipePath, R"JSON({ "schemaVersion": 2, "pipelineName": "Merged", "passes": [
        { "id": "Cull", "type": "ComputeShader", "enabled": true, "dispatch": { "x": 1, "y": 1, "z": 1 } } ] })JSON");
    const auto textOfFile = [&pipePath]()
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(pipePath, text));
        return std::string(text);
    };
    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_TRUE(pipe.Load());
    Editor::UndoRedoService undo;
    UIElement root("div");
    BuildInspector(pipe, root, &undo);
    const auto switchPass = [&root](bool isEnabled)
    {
        auto* enabled = dynamic_cast<Toggle*>(root.FindById("rp-pass-0-enabled"_sid));
        ASSERT_NE(enabled, nullptr);
        SwitchInADispatch(*enabled, isEnabled);
    };
    ASSERT_NO_FATAL_FAILURE(switchPass(false));
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    const std::string merged = "<<<<<<< HEAD\n" + textOfFile();
    WriteTextFile(pipePath, merged);
    ASSERT_EQ(pipe.Reload(), ReloadOutcome::Failed);
    ASSERT_NO_FATAL_FAILURE(switchPass(true));
    EXPECT_EQ(textOfFile(), merged) << "the edit wrote over the merge";
    undo.Undo();
    EXPECT_EQ(textOfFile(), merged) << "Undo wrote over the merge";

    UIElement afterwards("div");
    BuildInspector(pipe, afterwards);
    EXPECT_NE(EditorTesting::FindLabel(afterwards, Editor::kFileDoesNotLoadNotice), nullptr)
        << "the inspector does not say why it saves nothing";

    const std::string pulled = merged.substr(merged.find('\n') + 1) + "\n";
    WriteTextFile(pipePath, pulled);
    ASSERT_EQ(pipe.Reload(), ReloadOutcome::Reloaded);
    undo.Redo();
    undo.Undo();
    EXPECT_EQ(textOfFile(), pulled) << "Undo wrote over a pull that loads";
}

// A pipeline that is JSON and misses a field does not load. A person repairs it in this inspector.
TEST(RenderPipelineInspector, APipelineThatIsJsonAndDoesNotLoadCanBeEdited)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipePath = tmpDir.Path() / "NoVersion.rendergraph";
    WriteTextFile(pipePath, R"JSON({ "pipelineName": "NoVersion", "passes": [
        { "id": "Cull", "type": "ComputeShader", "enabled": true, "dispatch": { "x": 1, "y": 1, "z": 1 } } ] })JSON");
    RenderPipelineAsset pipe(GUID::Generate(), pipePath);
    ASSERT_FALSE(pipe.Load());
    UIElement root("div");
    BuildInspector(pipe, root);
    EXPECT_EQ(EditorTesting::FindLabel(root, Editor::kFileDoesNotLoadNotice), nullptr) << "this pipeline can be edited";
    auto* enabled = dynamic_cast<Toggle*>(root.FindById("rp-pass-0-enabled"_sid));
    ASSERT_NE(enabled, nullptr);
    SwitchInADispatch(*enabled, false);
    String text;
    ASSERT_TRUE(ReadFileTextShared(pipePath, text));
    EXPECT_NE(std::string(text).find("\"enabled\": false"), std::string::npos) << text;
}

// Without an asset manager the inspector still builds, leaves Set Active Pipeline disabled,
// and ignores programmatic clicks instead of asserting on a null manager.
TEST(RenderPipelineInspector, BuildsSetActiveButtonWithoutAnAssetManager)
{
    ScopedWithoutAssetManager withoutAssetManager;
    ASSERT_EQ(EngineCore::GetInstance().TryGetAssetManager(), nullptr);

    const TestUtils::ScopedTempDir tempDirectory{TestUtils::MakeUniqueTempDirectory("ge_editor_tests")};
    const std::filesystem::path pipelinePath = tempDirectory.Path() / "NoEngine.rendergraph";
    WriteTextFile(pipelinePath, R"JSON({ "schemaVersion": 2, "pipelineName": "NoEngine", "passes": [] })JSON");

    RenderPipelineAsset pipeline(GUID::Generate(), pipelinePath);
    ASSERT_TRUE(pipeline.Load());
    ASSERT_TRUE(pipeline.GetErrors().empty());

    UIElement root("div");
    BuildInspector(pipeline, root);

    UIElement* activeRow = EditorTesting::FindLabelRow(root, "Active");
    ASSERT_NE(activeRow, nullptr);
    Button* activeButton = EditorTesting::FindFirst<Button>(*activeRow);
    ASSERT_NE(activeButton, nullptr);
    EXPECT_EQ(activeButton->GetText(), "Set Active Pipeline");
    EXPECT_FALSE(activeButton->IsEnabled());

    activeButton->TriggerClick();
}
