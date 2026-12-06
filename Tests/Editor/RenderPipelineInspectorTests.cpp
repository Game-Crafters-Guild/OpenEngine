#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "InspectorRegistry.h"
#include "Inspectors/RenderPipelineInspector.h"

#include "Assets/RenderPipelineAsset.h"
#include "UI/Controls/Foldout.h"
#include "UI/UIElement.h"

#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"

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
void BuildInspector(RenderPipelineAsset& pipe, UIElement& root)
{
    RegisterRenderPipelineInspector();
    InspectorFn* fn = InspectorRegistry::Get().TryGetAssetInspector(AssetType::RenderPipeline);
    ASSERT_NE(fn, nullptr);
    InspectorContext context{};
    context.Parent = &root;
    context.Object = &pipe;
    (*fn)(context);
}
} // namespace

// The inspector reads the engine's asset manager, so the tests run on the process's shared editor engine.
class RenderPipelineInspector : public EditorTesting::SharedEditorEngineTest
{
};

TEST_F(RenderPipelineInspector, BuildsUiForComputeAndFullscreenPasses)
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
TEST_F(RenderPipelineInspector, OnlyPadOrPadAndADigitIsTakenForPadding)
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
TEST_F(RenderPipelineInspector, AResourceIdKeepsOnlyAsciiLettersDigitsAndThreeMarks)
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
TEST_F(RenderPipelineInspector, AFoldoutTheUserOpenedStaysOpenWhenTheInspectorIsBuiltAgain)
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
