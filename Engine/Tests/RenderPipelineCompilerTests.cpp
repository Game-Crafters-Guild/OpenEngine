#include <gtest/gtest.h>

#include "../Source/Core/EngineShaderPath.h"
#include "Assets/RenderPipelineAsset.h"
#include "AssetCore/GUID.h"
#include "Logger/Logger.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/Pipeline/ExpressionEvaluator.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "Platform/Process.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainGrass/RegisterTerrainGrass.h"
#include "EngineLogCapture.h"
#include "FrameOrchestratorTestAccess.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
// The registry the fleet gate compiles against is the runtime's: the engine's
// own node types through the function FrameOrchestrator::Initialize calls, and
// the engine modules' node types through the entry points
// EngineCore::EnableRenderingLoop calls. Nothing here names a pass type, so a
// node type registered by the runtime is known to the compiler by construction.
// Plugin registrations are not replayed: no plugin registers a node type, and
// no repo blueprint names one.
RenderPipelineNodeRegistry BuildRegistry()
{
    RenderPipelineNodeRegistry reg;
    Nodes::RegisterEngineNodeTypes(reg);
    TerrainECS::RegisterTerrainPipelineNodes(reg);
    CBTTerrainECS::RegisterCBTPipelineNodes(reg);
    TerrainGrass::RegisterTerrainGrassPipelineNodes(reg);
    Ocean::RegisterOceanPipelineNodes(reg);
    return reg;
}

RenderPipelineBlueprint CompileText(const std::string& json, const RenderPipelineNodeRegistry& reg)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("test.rendergraph"));
    Vector<uint8> data(json.begin(), json.end());
    asset.LoadFromData(data);
    RenderPipelineCompiler compiler;
    return compiler.Compile(asset, reg);
}

RenderPipelineBlueprint CompileText(const std::string& json)
{
    return CompileText(json, BuildRegistry());
}

int CountSeverity(const RenderPipelineBlueprint& bp, PipelineIssueSeverity sev)
{
    int n = 0;
    for (const auto& i : bp.issues)
        if (i.severity == sev)
            ++n;
    return n;
}

bool HasIssue(const RenderPipelineBlueprint& bp, PipelineIssueSeverity sev, const std::string& substr)
{
    for (const auto& i : bp.issues)
        if (i.severity == sev && i.message.find(substr) != std::string::npos)
            return true;
    return false;
}

std::string IssuesToString(const RenderPipelineBlueprint& bp)
{
    std::ostringstream os;
    for (const auto& i : bp.issues)
        os << "\n  [" << static_cast<int>(i.severity) << "] " << i.message
           << (i.nodeId.empty() ? "" : (" (node " + i.nodeId + ")"));
    return os.str();
}

// Reproduces MaterializeBuffer's size-expression seeding order (constants ->
// this view's extent -> resource-local variables), so a fixture can assert the
// evaluated byte size a materializer WOULD produce without spinning up a device.
double EvalBufferSize(const RenderPipelineBlueprint& bp, const std::string& name, uint32_t w,
                      uint32_t h)
{
    for (const auto& r : bp.resources)
    {
        if (r.name != name)
            continue;
        const nlohmann::json jr = nlohmann::json::parse(r.resourceJson);
        const auto& sz = jr.at("size");
        std::unordered_map<std::string, double> vars;
        for (const auto& kv : bp.constants)
            vars[kv.first] = kv.second;
        vars["renderWidth"] = static_cast<double>(w);
        vars["renderHeight"] = static_cast<double>(h);
        if (sz.contains("variables"))
            Expr::BuildVariables(sz["variables"], vars, nullptr);
        double out = 0.0;
        Expr::EvalExpression(sz["expression"].get<std::string>(), vars, out, nullptr);
        return out;
    }
    return -1.0;
}
} // namespace

// ── Ref resolution ──────────────────────────────────────────────────────────

TEST(RenderPipelineCompiler, TypoedResourceRefIsErrorWithSuggestion)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "T",
      "resources": { "SceneColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "SceneColor" },
        { "id": "Copy",  "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uSrc": "SceneColorr" }, "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "SceneColorr")) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "did you mean 'SceneColor'"))
        << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, ResolvableRefsProduceNoError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": { "SceneColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "Sky",   "type": "SkyRender", "output": "View.Color" },
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "SceneColor" },
        { "id": "Copy",  "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uSrc": "SceneColor", "uSky": "View.Color" }, "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, PassthroughInputMustNameAnOwnInput)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "Combine", "type": "FullscreenShader", "shaderPkg": "combine.shaderpkg",
          "inputs": { "uHDR": "View.Color" }, "output": "View.Resolve",
          "passthroughInput": "uMissing" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "passthroughInput")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, UnknownPipelineOutputRefIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [ { "id": "World", "type": "WorldRender" } ],
      "outputs": { "FinalColor": "View.Nonexistent" }
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "View.Nonexistent")) << IssuesToString(bp);
}

// A pass that reads a declared resource no pass writes samples a pool texture nothing wrote. The
// compiler refuses the read and names the pass, the resource and the fix.
TEST(RenderPipelineCompiler, AReadOfADeclaredResourceThatNoPassWritesIsRefusedWithTheFix)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "NoWriter",
      "resources": {
        "SceneColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView" },
        "BloomColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView" }
      },
      "passes": [
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "SceneColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "SceneColor", "uBloom": "BloomColor" }, "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_EQ(CountSeverity(bp, PipelineIssueSeverity::Error), 1) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "pass 'Composite' reads 'BloomColor', which the pipeline declares but no pass writes. Add "
                         "the pass that writes 'BloomColor' or correct the name it writes, or remove the read"))
        << IssuesToString(bp);
}

// A writer that is present but disabled keeps the read accepted: enabling the pass is a setting, not
// an authoring defect.
TEST(RenderPipelineCompiler, ADisabledWriterKeepsTheReadOfItsResourceAccepted)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "DisabledWriter",
      "resources": {
        "SceneColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView" },
        "BloomColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView" }
      },
      "passes": [
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "SceneColor" },
        { "id": "Bloom", "type": "FullscreenShader", "shaderPkg": "bloom.shaderpkg", "enabled": false,
          "inputs": { "uScene": "SceneColor" }, "output": "BloomColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "SceneColor", "uBloom": "BloomColor" }, "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// A compute pass writes a buffer it binds with a storage-write usage or fills by "uniformWrites"; a
// later pass that reads either buffer has a writer.
TEST(RenderPipelineCompiler, ABufferAComputePassMarksAsWrittenHasAWriter)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "AccessWrites",
      "resources": {
        "MinMax": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"], "size": { "bytes": 8 } },
        "Params": { "kind": "Buffer", "memoryUsage": "Upload", "usage": ["ConstantBuffer"], "size": { "bytes": 16 } }
      },
      "passes": [
        { "id": "Bake", "type": "ComputeShader", "shaderPkg": "bake.shaderpkg", "dispatch": { "x": 1, "y": 1, "z": 1 },
          "buffers": { "NoiseMinMax": "MinMax", "BakeParams": "Params" },
          "bufferUsages": { "NoiseMinMax": "StorageWrite" },
          "uniformWrites": { "BakeParams": { "u32x4": [1, 2, 3, 4] } } },
        { "id": "Normalize", "type": "ComputeShader", "shaderPkg": "normalize.shaderpkg",
          "dispatch": { "x": 1, "y": 1, "z": 1 },
          "buffers": { "NoiseMinMax": "MinMax", "BakeParams": "Params" },
          "bufferUsages": { "NoiseMinMax": "StorageRead" } }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// A buffer that starts at zero (zeroOnCreate, perFrameCopies) is a history whose zeros read as "not
// written yet", so a read of it with no writer is defined.
TEST(RenderPipelineCompiler, AReadOfABufferThatStartsAtZeroNeedsNoWriter)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "ZeroStart",
      "resources": {
        "ExposureHistory": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
                             "size": { "bytes": 16 }, "zeroOnCreate": true },
        "CarriedHistory": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
                            "size": { "bytes": 16 }, "perFrameCopies": true }
      },
      "passes": [
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "View.Color" },
          "buffers": { "uExposure": "ExposureHistory", "uCarried": "CarriedHistory" }, "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// Only buffer materialization zeroes memory: a texture with "zeroOnCreate" still needs a writer, and
// the error for a buffer names the zero-start fix.
TEST(RenderPipelineCompiler, OnlyABufferStartsAtZero)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ZeroStartKinds",
      "resources": {
        "MaskHistory": { "kind": "Texture", "format": "RGBA8_UNORM", "zeroOnCreate": true },
        "Params": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"], "size": { "bytes": 16 } }
      },
      "passes": [
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "View.Color", "uMask": "MaskHistory" }, "buffers": { "uParams": "Params" },
          "output": "View.Resolve" }
      ]
    })json");
    EXPECT_EQ(CountSeverity(bp, PipelineIssueSeverity::Error), 2) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "reads 'MaskHistory', which the pipeline declares but no pass writes. Add the pass that "
                         "writes 'MaskHistory' or correct the name it writes, or remove the read"))
        << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "'MaskHistory' or correct the name it writes, or remove "
                                                            "the read. For a history buffer"))
        << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "reads 'Params', which the pipeline declares but no pass writes. Add the pass that writes "
                         "'Params' or correct the name it writes, or remove the read. For a history buffer that "
                         "starts empty, add \"zeroOnCreate\": true to its declaration"))
        << IssuesToString(bp);
}

// The names the engine writes with no pass: the view targets the spine seeds and the bloom delta the
// instance imports. A graph may declare them and read them with no writer. View.NormalRoughness is not
// one of them: the world pass writes it.
TEST(RenderPipelineCompiler, OnlyTheEngineSeededNamesCountAsWrittenWithNoPass)
{
    const auto seeded = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "Seeded",
      "resources": {
        "View.Color": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.Depth": { "kind": "Texture", "format": "D32_FLOAT" },
        "View.Resolve": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.DepthResolved": { "kind": "Texture", "format": "D32_FLOAT" },
        "View.BloomSampleDelta": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" }
      },
      "passes": [
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uColor": "View.Color", "uDepth": "View.Depth", "uResolve": "View.Resolve",
                      "uDepthResolved": "View.DepthResolved", "uBloomDelta": "View.BloomSampleDelta" },
          "output": "LDRColor" }
      ],
      "outputs": { "FinalColor": "LDRColor" }
    })json");
    EXPECT_FALSE(seeded.HasErrors()) << IssuesToString(seeded);

    const auto normals = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "NoWorldPass",
      "resources": { "View.NormalRoughness": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" } },
      "passes": [
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "View.Color", "uNormals": "View.NormalRoughness" }, "output": "View.Resolve" }
      ]
    })json");
    EXPECT_EQ(CountSeverity(normals, PipelineIssueSeverity::Error), 1) << IssuesToString(normals);
    EXPECT_TRUE(HasIssue(normals, PipelineIssueSeverity::Error, "reads 'View.NormalRoughness'"))
        << IssuesToString(normals);
}

// A node type that registers no resource fields (a project's type) has unknown writes: it counts as
// writing every resource name its JSON holds, so the pass that reads its output is not refused.
TEST(RenderPipelineCompiler, ATypeWithNoResourceFieldsWritesTheNamesItsPassHolds)
{
    RenderPipelineNodeRegistry reg = BuildRegistry();
    ASSERT_TRUE(reg.Register("MissionBlur", [] { return std::unique_ptr<IRenderPipelineNode>{}; }, true));
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ProjectType",
      "resources": { "BlurColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" } },
      "passes": [
        { "id": "Blur", "type": "MissionBlur", "source": "View.Color", "output": "BlurColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uBlur": "BlurColor" }, "output": "View.Resolve" }
      ]
    })json", reg);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// The world pass draws into the reflection G-buffer slices and publishes the DDGI resolves, and the
// depth resolve publishes the occluder depth: a graph may declare these names and read them.
TEST(RenderPipelineCompiler, TheNamesEnginePassesWriteOutsideTheirFieldsHaveAWriter)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "EngineWrites",
      "resources": {
        "View.NormalRoughness": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.SSRSpecularWeight": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.SSRSpecularRadiance": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.DDGIResolveRough": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.DDGIResolveGlossy": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.DDGIResolveIrradiance": { "kind": "Texture", "format": "R16G16B16A16_FLOAT" },
        "View.OccluderDepthResolved": { "kind": "Texture", "format": "D32_FLOAT" }
      },
      "passes": [
        { "id": "ViewParams", "type": "ViewParamsUpload" },
        { "id": "Resolve", "type": "DepthResolve" },
        { "id": "World", "type": "WorldRender" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uNormals": "View.NormalRoughness", "uWeight": "View.SSRSpecularWeight",
                      "uRadiance": "View.SSRSpecularRadiance", "uRough": "View.DDGIResolveRough",
                      "uGlossy": "View.DDGIResolveGlossy", "uIrradiance": "View.DDGIResolveIrradiance",
                      "uOccluders": "View.OccluderDepthResolved" },
          "output": "View.Resolve" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

namespace
{
// A FullscreenShader pass that binds MaskImage and Counts with `usage`, and a pass that reads both.
RenderPipelineBlueprint CompileFullscreenWritesWithUsage(const std::string& usage)
{
    return CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "FullscreenWrites",
      "resources": {
        "MaskImage": { "kind": "Texture", "format": "RGBA8_UNORM", "usage": ["ShaderResource", "Storage"] },
        "Counts": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"], "size": { "bytes": 16 } }
      },
      "passes": [
        { "id": "Mask", "type": "FullscreenShader", "shaderPkg": "mask.shaderpkg",
          "inputs": { "uScene": "View.Color", "uMask": "MaskImage" }, "inputUsages": { "uMask": ")json" +
                       usage + R"json(" },
          "buffers": { "uCounts": "Counts" }, "bufferUsages": { "uCounts": ")json" + usage + R"json(" },
          "output": "MaskedColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "MaskedColor", "uMask": "MaskImage" }, "buffers": { "uCounts": "Counts" },
          "output": "View.Resolve" }
      ]
    })json");
}

// A ComputeShader pass that binds the Noise image with the access maps `usages`, and a pass that reads it.
RenderPipelineBlueprint CompileComputeImageWithUsages(const std::string& usages)
{
    return CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ComputeImageWrites",
      "resources": {
        "Noise": { "kind": "Texture", "format": "RGBA8_UNORM", "usage": ["ShaderResource", "Storage"] }
      },
      "passes": [
        { "id": "Bake", "type": "ComputeShader", "shaderPkg": "bake.shaderpkg",
          "dispatch": { "x": 1, "y": 1, "z": 1 }, "inputs": { "uNoise": "Noise" }, )json" +
                       usages + R"json( },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "View.Color", "uNoise": "Noise" }, "output": "View.Resolve" }
      ]
    })json");
}
} // namespace

// A FullscreenShader writes a binding whose usage is a write ("StorageWrite", "UAV", in any case) and
// only reads one marked "StorageReadWrite", as the node declares it to the render graph. A binding it
// only writes is not a read, so the writer is never refused as a reader of its own output.
TEST(RenderPipelineCompiler, AFullscreenPassWritesTheBindingsItsUsagesMarkAsWrites)
{
    for (const char* usage : {"StorageWrite", "storageWrite", "UAV"})
    {
        const auto written = CompileFullscreenWritesWithUsage(usage);
        EXPECT_FALSE(written.HasErrors()) << usage << IssuesToString(written);
    }
    const auto readWrite = CompileFullscreenWritesWithUsage("StorageReadWrite");
    EXPECT_EQ(CountSeverity(readWrite, PipelineIssueSeverity::Error), 4) << IssuesToString(readWrite);
    EXPECT_TRUE(HasIssue(readWrite, PipelineIssueSeverity::Error, "pass 'Composite' reads 'Counts'"))
        << IssuesToString(readWrite);
    EXPECT_TRUE(HasIssue(readWrite, PipelineIssueSeverity::Error, "pass 'Mask' reads 'MaskImage'"))
        << IssuesToString(readWrite);
}

// A ComputeShader writes an image whose "inputUsages" entry is a write and declares a
// "StorageReadWrite" image as a read. It reads "textureUsages" only when the pass has no "inputUsages".
TEST(RenderPipelineCompiler, AComputePassWritesTheImagesItsInputUsagesMarkAsWrites)
{
    EXPECT_FALSE(CompileComputeImageWithUsages(R"("inputUsages": { "uNoise": "StorageWrite" })").HasErrors());
    EXPECT_FALSE(CompileComputeImageWithUsages(R"("textureUsages": { "uNoise": "StorageWrite" })").HasErrors());
    EXPECT_TRUE(CompileComputeImageWithUsages(R"("inputUsages": { "uNoise": "StorageReadWrite" })").HasErrors());
    EXPECT_TRUE(CompileComputeImageWithUsages(
                    R"("inputUsages": { "uOther": "StorageWrite" }, "textureUsages": { "uNoise": "StorageWrite" })")
                    .HasErrors());
}

// A ComputeShader reads and writes a buffer marked "StorageReadWrite", so the pass is the buffer's writer.
TEST(RenderPipelineCompiler, AComputePassWritesTheBufferItMarksStorageReadWrite)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ComputeReadWrite",
      "resources": {
        "Counts": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"], "size": { "bytes": 16 } }
      },
      "passes": [
        { "id": "Count", "type": "ComputeShader", "shaderPkg": "count.shaderpkg",
          "dispatch": { "x": 1, "y": 1, "z": 1 },
          "buffers": { "uCounts": "Counts" }, "bufferUsages": { "uCounts": "StorageReadWrite" } },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "composite.shaderpkg",
          "inputs": { "uScene": "View.Color" }, "buffers": { "uCounts": "Counts" }, "output": "View.Resolve" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// ── Resource blob enums ───────────────────────────────────────────────────────

TEST(RenderPipelineCompiler, BadTextureFormatIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": { "Foo": { "kind": "Texture", "format": "RGBA8_BOGUS" } },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "unknown texture format")) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "RGBA8_BOGUS")) << IssuesToString(bp);
}

// "resolve" sizes a texture from one view's colour where it is first used. A texture shared by every view has no one
// view to follow, and the crossing's own output is first used before the crossing republishes that colour.
TEST(RenderPipelineCompiler, ResolveBasisIsRefusedOnASharedTextureAndOnTheCrossingsOutput)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2,
      "resources": {
        "Shared": { "kind": "Texture", "scope": "Frame", "format": "RGBA8_UNORM", "extent": { "basis": "resolve" } },
        "PerViewPost": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "resolve" } },
        "Upscaled": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "resolve" } }
      },
      "passes": [
        { "id": "World", "type": "WorldRender" },
        { "id": "RenderScaleUpscale", "type": "RenderScaleUpscale", "input": "View.Color", "output": "Upscaled" }
      ]
    })json");
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "resource 'Shared': extent basis \"resolve\""))
        << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "resource 'Upscaled': extent basis \"resolve\""))
        << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "resource 'PerViewPost'")) << IssuesToString(bp);
}

// An extent basis the compiler does not know is a load error that names the resource, the word and the known values.
TEST(RenderPipelineCompiler, UnknownExtentBasisIsError)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2,
      "resources": {
        "Typo": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "resolv" } },
        "Known": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "Output" } }
      },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json");
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "resource 'Typo': unknown extent basis 'resolv' (expected render, output or resolve)"))
        << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "resource 'Known'")) << IssuesToString(bp);
}

// With no colorResolveTarget, View.Resolve is the display target from the start, so "resolve" sizes as "output". The
// loader says so once per pipeline, and says nothing when the pipeline names the target.
TEST(RenderPipelineCompiler, ResolveBasisWithoutAColorResolveTargetIsWarnedOnce)
{
    const std::string resources = R"json(
        "SceneColor": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM" },
        "PostA": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "resolve" } },
        "PostB": { "kind": "Texture", "scope": "PerView", "format": "RGBA8_UNORM", "extent": { "basis": "resolve" } })json";
    const auto without = CompileText(R"json({ "schemaVersion": 2, "name": "NoTarget", "resources": {)json" + resources +
                                     R"json(}, "passes": [ { "id": "World", "type": "WorldRender" } ] })json");
    const std::string warning = "pipeline 'NoTarget': extent basis \"resolve\" needs a colorResolveTarget";
    size_t warnings = 0;
    for (const auto& issue : without.issues)
        warnings += issue.severity == PipelineIssueSeverity::Warning && issue.message.find(warning) != std::string::npos;
    EXPECT_EQ(warnings, 1u) << IssuesToString(without);

    const auto with = CompileText(R"json({ "schemaVersion": 2, "name": "WithTarget", "resources": {)json" + resources +
                                  R"json(}, "passes": [ { "id": "World", "type": "WorldRender",
                                  "colorResolveTarget": "SceneColor" } ] })json");
    EXPECT_FALSE(HasIssue(with, PipelineIssueSeverity::Warning, "colorResolveTarget")) << IssuesToString(with);
}

TEST(RenderPipelineCompiler, BadBufferUsageIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": { "Buf": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Nonsense"],
                              "size": { "bytes": 256 } } },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "unknown buffer usage")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, BadMemoryUsageIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": { "Buf": { "kind": "Buffer", "memoryUsage": "Wherever", "usage": ["Storage"],
                              "size": { "bytes": 256 } } },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "unknown memoryUsage")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, BadSizeExpressionIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": { "Buf": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
                              "size": { "expression": "renderWidth * unknownVar" } } },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "size expression")) << IssuesToString(bp);
}

// ── shaderPkg ─────────────────────────────────────────────────────────────────

TEST(RenderPipelineCompiler, EmptyRequiredShaderPkgIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [ { "id": "FX", "type": "FullscreenShader", "output": "View.Resolve" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "requires a non-empty 'shaderPkg'"))
        << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, MissingShaderPkgFileIsError)
{
    // Absolute path to a file that does not exist takes ResolveShaderPath's
    // absolute branch (no throw), so this exercises the "resolver configured,
    // pkg not found -> Error" path without mutating the global resolver.
    const std::filesystem::path missing =
        std::filesystem::temp_directory_path() / "ge_s2_no_such_pkg.shaderpkg";
    std::error_code ec;
    std::filesystem::remove(missing, ec);
    std::string json = R"json({
      "schemaVersion": 2,
      "passes": [ { "id": "FX", "type": "FullscreenShader", "shaderPkg": ")json";
    json += missing.generic_string();
    json += R"json(", "output": "View.Resolve" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "could not be loaded")) << IssuesToString(bp);
    // The error states the fix: a pipeline that names a removed shader is repaired by the user.
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "or delete the pass")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "needs a")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, ReflectionSkippedWhenResolverUnconfigured)
{
    // A relative pkg name with no shader path resolver configured (this
    // lightweight test exe never configures one) makes ResolveShaderPath throw;
    // the compiler must then skip all pkg checks rather than Error, and produce
    // no reflection warnings.
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "FX", "type": "FullscreenShader", "shaderPkg": "relative.shaderpkg",
          "output": "View.Resolve",
          "pushConstants": { "definitelyNotAMember": 1.0 },
          "inputs": { "uNotABinding": "View.Color" } }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "pushConstant")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "set-0 binding")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "could not be loaded")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, BogusPushConstantAndBindingAreWarnings)
{
    // Stage a tiny shaderpkg with one push-constant member and one set-0
    // binding, referenced by an absolute path (bypasses the resolver), then
    // assert the reflection name checks flag the bogus keys as Warnings.
    using namespace GameEngine::Rendering;
    ShaderMeta meta;
    meta.Version = 1;
    PushConstantRangeMeta pc;
    pc.Name = "pc";
    Member goodMember;
    goodMember.Name = "goodKey";
    goodMember.Size = 4;
    pc.Block.Members.push_back(goodMember);
    pc.Block.Size = 4;
    pc.Size = 4;
    meta.PushConstants.push_back(pc);
    DescriptorSetMeta set0;
    set0.Set = 0;
    DescriptorBindingMeta binding;
    binding.Binding = 0;
    binding.Name = "uGood";
    binding.Type = ShaderMetaBindingType::kCombinedImageSampler;
    set0.Bindings.push_back(binding);
    meta.Sets.push_back(set0);

    const std::filesystem::path pkgPath =
        std::filesystem::temp_directory_path() / "ge_s2_reflect_test.shaderpkg";
    std::unordered_map<std::string, std::vector<uint8_t>> stages;
    stages["vs"] = {1, 2, 3, 4};
    stages["fs"] = {5, 6, 7, 8};
    std::string saveErr;
    ASSERT_TRUE(SaveShaderPkg(pkgPath, meta, stages, std::nullopt, &saveErr)) << saveErr;

    // Guard: if the just-written pkg can't be loaded back in this environment,
    // the reflection path can't be exercised — skip rather than false-fail.
    ShaderPackage probe;
    std::string loadErr;
    if (!LoadShaderPkg(pkgPath.generic_string(), ShaderSourceKind::SpirV, probe, &loadErr))
        GTEST_SKIP() << "staged shaderpkg not loadable in this environment: " << loadErr;

    std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "FX", "type": "FullscreenShader", "shaderPkg": ")json";
    json += pkgPath.generic_string();
    json += R"json(", "output": "View.Resolve",
          "pushConstants": { "goodKey": 1.0, "badKey": 2.0 },
          "inputs": { "uGood": "View.Color", "uBad": "View.Color" } }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "badKey")) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "uBad")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "goodKey")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "'uGood'")) << IssuesToString(bp);

    std::error_code ec;
    std::filesystem::remove(pkgPath, ec);
}

namespace
{
// A package in the temporary folder with stage bytes for `stages`. Its reflection lists them when
// `listStages` is true. The constructor fails the test when the package cannot be loaded back. Removed on exit.
class StagedProgram
{
  public:
    StagedProgram(const std::string& name, const std::vector<std::string>& stages, bool listStages = true)
        : m_Path(std::filesystem::temp_directory_path() / (name + ".shaderpkg"))
    {
        GameEngine::Rendering::ShaderMeta meta;
        std::unordered_map<std::string, std::vector<uint8_t>> bytes;
        for (const std::string& stage : stages)
        {
            bytes[stage] = {1, 2, 3, 4};
            if (!listStages)
                continue;
            meta.EntryPoints[stage] = "main";
            meta.Stages[stage] = GameEngine::Rendering::StageMeta{};
        }
        std::string error;
        const bool saved = GameEngine::Rendering::SaveShaderPkg(m_Path, meta, bytes, std::nullopt, &error);
        EXPECT_TRUE(saved) << error;
        if (!saved)
            return;
        GameEngine::Rendering::ShaderPackage loaded;
        m_LoadsBack = GameEngine::Rendering::LoadShaderPkg(Path(), GameEngine::Rendering::ShaderSourceKind::SpirV,
                                                           loaded, &error);
        EXPECT_TRUE(m_LoadsBack) << "the staged package '" << Path() << "' cannot be loaded back: " << error;
    }
    ~StagedProgram()
    {
        std::error_code ec;
        std::filesystem::remove(m_Path, ec);
    }
    StagedProgram(const StagedProgram&) = delete;
    StagedProgram& operator=(const StagedProgram&) = delete;

    std::string Path() const { return m_Path.generic_string(); }
    bool LoadsBack() const { return m_LoadsBack; }

  private:
    std::filesystem::path m_Path;
    bool m_LoadsBack = false;
};

// One pass of `type` that names `package`, with the keys the type reads after `otherKeys` (each followed
// by a comma).
std::string OneProgramPass(const std::string& type, const std::string& package, const std::string& otherKeys = {})
{
    const std::string keys = type == "ComputeShader" ? R"("dispatch": { "x": 1, "y": 1, "z": 1 })"
                                                     : R"("output": "View.Resolve")";
    return R"json({ "schemaVersion": 2, "passes": [ { "id": "Bloom", "type": ")json" + type +
           R"json(", "shaderPkg": ")json" + package + R"json(", )json" + otherKeys + keys + " } ] }";
}

// One ComputeShader pass that names `package` and lists `fallbacks`, a JSON array's quoted entries.
std::string ComputePassWithFallbacks(const std::string& package, const std::string& fallbacks)
{
    return R"json({ "schemaVersion": 2, "passes": [ { "id": "DepthMinMax", "type": "ComputeShader", "shaderPkg": ")json" +
           package + R"json(", "shaderPkgFallbacks": [ )json" + fallbacks +
           R"json( ], "dispatch": { "x": 1, "y": 1, "z": 1 } } ] })json";
}
} // namespace

TEST(RenderPipelineCompiler, AFullscreenPassThatNamesAComputeProgramIsRefused)
{
    const StagedProgram program("ge_kind_compute_in_fullscreen", {"cs"});
    ASSERT_TRUE(program.LoadsBack());
    for (const std::string type : {"FullscreenShader", "TemporalFullscreenShader"})
    {
        const auto bp = CompileText(OneProgramPass(type, program.Path()));
        EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
        EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                             "pass 'Bloom' (" + type + ") names shaderPkg '" + program.Path() +
                                 "', which is a compute program; a " + type +
                                 " pass needs a vertex and fragment program (\"vs\" and \"fs\" stages)"))
            << IssuesToString(bp);
        EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                             "change the pass's \"type\" to \"ComputeShader\" and give it a \"dispatch\""))
            << IssuesToString(bp);
    }
}

TEST(RenderPipelineCompiler, AComputePassThatNamesAVertexAndFragmentProgramIsRefused)
{
    const StagedProgram program("ge_kind_draw_in_compute", {"vs", "fs"});
    ASSERT_TRUE(program.LoadsBack());
    const auto bp = CompileText(OneProgramPass("ComputeShader", program.Path()));
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "pass 'Bloom' (ComputeShader) names shaderPkg '" + program.Path() +
                             "', which is a vertex and fragment program; a ComputeShader pass needs a compute "
                             "program (\"cs\" stage)"))
        << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "change the pass's \"type\" to \"FullscreenShader\" and give it an \"output\""))
        << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, APassThatNamesTheKindOfProgramItNeedsCompiles)
{
    const StagedProgram draw("ge_kind_draw", {"vs", "fs"});
    const StagedProgram compute("ge_kind_compute", {"cs"});
    ASSERT_TRUE(draw.LoadsBack());
    ASSERT_TRUE(compute.LoadsBack());
    for (const auto& [type, package] : {std::pair<std::string, std::string>{"FullscreenShader", draw.Path()},
                                        {"TemporalFullscreenShader", draw.Path()},
                                        {"ComputeShader", compute.Path()}})
    {
        const auto bp = CompileText(OneProgramPass(type, package));
        EXPECT_FALSE(bp.HasErrors()) << type << ": " << IssuesToString(bp);
    }
}

// A device that cannot run the node's package runs a fallback, so each fallback needs the pass's kind too.
// Red without the fallback check in ValidateBlueprint: the pass with the wrong fallback compiles. The stray
// fallback of a FullscreenShader pass is red when the check runs for every kind.
TEST(RenderPipelineCompiler, AFallbackOfTheWrongKindIsRefused)
{
    const StagedProgram compute("ge_kind_fallback_compute", {"cs"});
    const StagedProgram draw("ge_kind_fallback_draw", {"vs", "fs"});
    ASSERT_TRUE(compute.LoadsBack());
    ASSERT_TRUE(draw.LoadsBack());
    const auto refused = CompileText(ComputePassWithFallbacks(compute.Path(), "\"" + draw.Path() + "\""));
    EXPECT_TRUE(refused.HasErrors()) << IssuesToString(refused);
    EXPECT_TRUE(HasIssue(refused, PipelineIssueSeverity::Error,
                         "pass 'DepthMinMax' (ComputeShader) names the fallback '" + draw.Path() +
                             "' in \"shaderPkgFallbacks\", which is a vertex and fragment program; a ComputeShader "
                             "pass needs a compute program (\"cs\" stage)"))
        << IssuesToString(refused);

    // A fallback of the right kind compiles.
    const auto kept = CompileText(ComputePassWithFallbacks(compute.Path(), "\"" + compute.Path() + "\""));
    EXPECT_FALSE(kept.HasErrors()) << IssuesToString(kept);

    // A FullscreenShader node reads no "shaderPkgFallbacks", so a stray fallback of another kind is not refused.
    const auto stray = CompileText(OneProgramPass("FullscreenShader", draw.Path(), R"("shaderPkgFallbacks": [ ")" + compute.Path() + R"(" ], )"));
    EXPECT_FALSE(stray.HasErrors()) << IssuesToString(stray);
}

// A device that cannot run the node's package runs a fallback, so a fallback that does not exist is refused as
// the pass's own package is, by the pass's name and the fallback's name. Red without the fallback's
// MissingProgramIssue: the pipeline compiles.
TEST(RenderPipelineCompiler, AFallbackThatCannotBeLoadedIsRefusedByName)
{
    const StagedProgram compute("ge_missing_fallback_compute", {"cs"});
    ASSERT_TRUE(compute.LoadsBack());
    const std::filesystem::path missingPath = std::filesystem::temp_directory_path() / "ge_missing_fallback.shaderpkg";
    std::error_code ec;
    std::filesystem::remove(missingPath, ec);
    const std::string missing = missingPath.generic_string();

    const auto bp = CompileText(ComputePassWithFallbacks(compute.Path(), "\"" + compute.Path() + "\", \"" + missing + "\""));
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "pass 'DepthMinMax' (ComputeShader) names the fallback '" + missing +
                             "' in \"shaderPkgFallbacks\", which could not be loaded: "))
        << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "point that fallback at a package that exists, or remove it from \"shaderPkgFallbacks\""))
        << IssuesToString(bp);
    EXPECT_EQ(CountSeverity(bp, PipelineIssueSeverity::Error), 1) << IssuesToString(bp);
}

// A fallback the compiler cannot read yet is not refused: a relative name while no shader path resolver is
// installed (this test executable installs none), and a package only the preloaded reflection serves. Red when
// the fallback loop drops the resolver skip, or reads a fallback from the disk only.
TEST(RenderPipelineCompiler, AFallbackTheCompilerCannotReadYetIsNotRefused)
{
    const StagedProgram compute("ge_unread_fallback_compute", {"cs"});
    ASSERT_TRUE(compute.LoadsBack());
    ASSERT_FALSE(Rendering::Utils::HasShaderPathResolver());
    const auto relative = CompileText(ComputePassWithFallbacks(compute.Path(), R"("Shaders/ge_relative_fallback.shaderpkg")"));
    EXPECT_FALSE(relative.HasErrors()) << IssuesToString(relative);

    const std::filesystem::path servedPath = std::filesystem::temp_directory_path() / "ge_served_fallback.shaderpkg";
    std::error_code ec;
    std::filesystem::remove(servedPath, ec);
    const std::string served = servedPath.generic_string();
    const ShaderMetaLookup serveFallback = [&served](const std::string& package, Rendering::ShaderMeta& out)
    {
        if (package != served)
            return false;
        out.EntryPoints["cs"] = "main";
        out.Stages["cs"] = Rendering::StageMeta{};
        return true;
    };
    const std::string text = ComputePassWithFallbacks(compute.Path(), "\"" + served + "\"");
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("served.rendergraph"));
    ASSERT_TRUE(asset.LoadFromData(Vector<uint8>(text.begin(), text.end())));
    const auto bp = RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                                     UnknownPassTypes::Refused, serveFallback);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

// A module's newer load replaces its node type's registration in place, the kind too: a type registered
// again without a kind is not checked. Red when Register keeps the old kind on a reload.
TEST(RenderPipelineCompiler, ATypeRegisteredAgainWithoutAKindIsNotChecked)
{
    const StagedProgram draw("ge_kind_reloaded_draw", {"vs", "fs"});
    ASSERT_TRUE(draw.LoadsBack());
    const std::string json = R"json({ "schemaVersion": 2, "passes": [ { "id": "Probe", "type": "MissionCompute", "shaderPkg": ")json" +
                             draw.Path() + R"json(" } ] })json";
    RenderPipelineNodeRegistry reg = BuildRegistry();
    const auto factory = []
    { return std::unique_ptr<IRenderPipelineNode>{}; };
    {
        const ECS::ActiveRegistrationModuleScope load("MissionModule", 1);
        ASSERT_TRUE(reg.Register("MissionCompute", factory, true, {}, false, RenderPipelineProgramKind::Compute));
    }
    const auto checked = CompileText(json, reg);
    EXPECT_TRUE(HasIssue(checked, PipelineIssueSeverity::Error, "a MissionCompute pass needs a compute program"))
        << IssuesToString(checked);
    {
        const ECS::ActiveRegistrationModuleScope reload("MissionModule", 2);
        ASSERT_TRUE(reg.Register("MissionCompute", factory, true));
    }
    const auto unchecked = CompileText(json, reg);
    EXPECT_FALSE(unchecked.HasErrors()) << IssuesToString(unchecked);
}

// A package whose reflection lists no stages says nothing about its kind, so the pass is not refused for it.
TEST(RenderPipelineCompiler, AProgramThatListsNoStagesIsNotRefusedForItsKind)
{
    const StagedProgram program("ge_kind_unlisted", {"vs", "fs"}, /*listStages*/ false);
    ASSERT_TRUE(program.LoadsBack());
    const auto bp = CompileText(OneProgramPass("ComputeShader", program.Path()));
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
}

namespace
{
std::string RebuildActionWithoutStagedTools(const std::string& packageName)
{
    return GameEngine::Detail::ShaderPackageRebuildAction(packageName, {});
}

// Installs the engine's rebuild action for one scope and removes it on every exit
// path, a failed assertion included, so no later test in the binary loads with it.
class ScopedShaderPackageRebuildAction
{
  public:
    ScopedShaderPackageRebuildAction()
    {
        GameEngine::Rendering::SetShaderPackageRebuildAction(&RebuildActionWithoutStagedTools);
    }
    ~ScopedShaderPackageRebuildAction() { GameEngine::Rendering::SetShaderPackageRebuildAction(nullptr); }
    ScopedShaderPackageRebuildAction(const ScopedShaderPackageRebuildAction&) = delete;
    ScopedShaderPackageRebuildAction& operator=(const ScopedShaderPackageRebuildAction&) = delete;
};
} // namespace

TEST(RenderPipelineCompiler, AStalePackageVersionNamesTheRebuild)
{
    // An explicitly addressed stale package is refused, and the compile error
    // carries the loader's rebuild action: a package addressed by absolute path is
    // not one of the engine build's, so the action is the source cook tool.
    using namespace GameEngine::Rendering;
    const std::filesystem::path pkgPath =
        std::filesystem::temp_directory_path() / "ge_stale_version_test.shaderpkg";
    std::string saveErr;
    ASSERT_TRUE(SaveShaderPkg(pkgPath, ShaderMeta{}, {{"fs", {1, 2, 3, 4}}}, std::nullopt, &saveErr)) << saveErr;
    {
        std::fstream file(pkgPath, std::ios::in | std::ios::out | std::ios::binary);
        const uint32_t staleVersion = 1;
        file.seekp(8);
        file.write(reinterpret_cast<const char*>(&staleVersion), sizeof(staleVersion));
    }

    std::string json = R"json({
      "schemaVersion": 2,
      "passes": [ { "id": "FX", "type": "FullscreenShader", "shaderPkg": ")json";
    json += pkgPath.generic_string();
    json += R"json(", "output": "View.Resolve" } ]
    })json";
    const ScopedShaderPackageRebuildAction rebuildAction;
    const auto bp = CompileText(json);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "could not be loaded")) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "ShaderReflect")) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Error, "CompileShaderPkgs")) << IssuesToString(bp);

    std::error_code ec;
    std::filesystem::remove(pkgPath, ec);
}

// ── skipWhen + duplicate output (Warnings) ────────────────────────────────────

TEST(RenderPipelineCompiler, UnknownSkipWhenFieldIsWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "Bloom", "type": "FullscreenShader", "shaderPkg": "bloom.shaderpkg",
          "output": "View.Resolve", "skipWhen": { "bogusGate": 0.0 } }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "bogusGate")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, KnownSkipWhenFieldIsAccepted)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "Bloom", "type": "FullscreenShader", "shaderPkg": "bloom.shaderpkg",
          "output": "View.Resolve", "skipWhen": { "bloomActive": 0.0, "heightFogActive": 0.0 } }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "skipWhen")) << IssuesToString(bp);
}

// Two ENABLED passes inventing the same name that has NO declared target and is
// not a builtin — the genuine clobber the warning exists to catch.
TEST(RenderPipelineCompiler, DuplicateOutputNameIsWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg", "output": "DupTarget" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg", "output": "DupTarget" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "DupTarget")) << IssuesToString(bp);
}

// A disabled pass declares nothing at runtime, so it cannot collide: the second
// publisher being off leaves a single live writer — no warning (an off-by-default
// debug overlay re-using a name is the fleet's most common false positive).
TEST(RenderPipelineCompiler, DuplicateOutputFromDisabledPassIsNotWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg", "output": "DupTarget" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg", "output": "DupTarget", "enabled": false }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "DupTarget")) << IssuesToString(bp);
}

// A name DECLARED in "resources" is a sanctioned shared target: a ping-pong /
// in-place composite chain writes it from multiple enabled passes by design.
TEST(RenderPipelineCompiler, RepublishingDeclaredResourceIsNotWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "resources": {
        "PingPong": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView",
                      "usage": ["RenderTarget", "ShaderResource"] }
      },
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg", "output": "PingPong" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg", "inputs": { "uSrc": "PingPong" },
          "output": "PingPong", "blendMode": "Alpha" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "PingPong")) << IssuesToString(bp);
}

// A per-view builtin (View.Resolve) is republishable by design — the final
// resolve target is written by whichever post-FX pass runs last.
TEST(RenderPipelineCompiler, RepublishingViewBuiltinIsNotWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg", "output": "View.Resolve" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg", "output": "View.Resolve" }
      ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "published by")) << IssuesToString(bp);
}

// Every DepthResolve pass has the static publish View.OccluderDepthResolved: a second resolve into
// another target is valid and does not count as a second publisher of that name.
TEST(RenderPipelineCompiler, TwoDepthResolvePassesAreNotADuplicatePublish)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "TwoResolves",
      "passes": [
        { "id": "Resolve", "type": "DepthResolve" },
        { "id": "ResolvePostOcean", "type": "DepthResolve", "output": "View.DepthResolvedPostOcean",
          "poolName": "DepthResolvedPostOcean" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "is published by")) << IssuesToString(bp);
}

// Two WorldRender passes both publish the world pass's static names: no duplicate-publish warning.
TEST(RenderPipelineCompiler, TwoWorldRenderPassesAreNotADuplicatePublish)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "TwoWorldPasses",
      "passes": [
        { "id": "ViewParams", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "WorldAgain", "type": "WorldRender" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "is published by")) << IssuesToString(bp);
}

// Every pass of one type publishes that type's static names by design, so two AutoExposure passes do not
// warn for ExposureHistory, which the graph does not declare.
TEST(RenderPipelineCompiler, PassesOfOneTypeAreNotADuplicatePublishOfItsStaticNames)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "TwoExposures",
      "passes": [
        { "id": "Exposure", "type": "AutoExposure", "input": "View.Color" },
        { "id": "ExposureAgain", "type": "AutoExposure", "input": "View.Color" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_FALSE(HasIssue(bp, PipelineIssueSeverity::Warning, "is published by")) << IssuesToString(bp);
}

// Two node types that publish one static name clobber each other: the reader gets the later pass's resource.
TEST(RenderPipelineCompiler, TwoTypesThatPublishOneStaticNameAreADuplicatePublish)
{
    RenderPipelineNodeRegistry registry = BuildRegistry();
    ASSERT_TRUE(registry.Register(
        "SecondBackdrop", [] { return std::unique_ptr<IRenderPipelineNode>{}; }, true,
        RenderPipelineNodeResourceFields{.StaticPublishNames = {"SkyBackdrop"}}));
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "TwoBackdrops",
      "passes": [
        { "id": "Sky", "type": "SkyRender" },
        { "id": "Backdrop", "type": "SecondBackdrop" }
      ]
    })json", registry);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning,
                         "output name 'SkyBackdrop' is published by 2 enabled passes"))
        << IssuesToString(bp);
}

// A static publish still collides with a name an author chooses for another pass's output.
TEST(RenderPipelineCompiler, AnOutputNamedLikeAStaticPublishIsADuplicatePublish)
{
    const auto bp = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "StaticAndAuthored",
      "passes": [
        { "id": "Resolve", "type": "DepthResolve" },
        { "id": "Copy", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uDepth": "View.DepthResolved" }, "output": "View.OccluderDepthResolved" }
      ]
    })json");
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning,
                         "output name 'View.OccluderDepthResolved' is published by 2 enabled passes"))
        << IssuesToString(bp);
}

// ── Clean baseline ────────────────────────────────────────────────────────────

TEST(RenderPipelineCompiler, ValidForwardPlusShapedDocHasNoIssues)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "Mini",
      "resources": {
        "SceneColor": { "kind": "Texture", "format": "R16G16B16A16_FLOAT", "scope": "PerView",
                        "usage": ["RenderTarget", "ShaderResource"] },
        "ViewParams": { "kind": "Buffer", "memoryUsage": "Upload", "usage": ["ConstantBuffer"],
                        "size": { "bytes": 160 } }
      },
      "passes": [
        { "id": "ViewUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "Depth", "type": "DepthPrepass" },
        { "id": "Sky",   "type": "SkyRender", "output": "View.Color" },
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "SceneColor" },
        { "id": "Tonemap", "type": "FullscreenShader", "shaderPkg": "tonemap.shaderpkg",
          "inputs": { "uHDR": "SceneColor" }, "output": "View.Resolve",
          "skipWhen": { "bloomActive": 0.0 } }
      ],
      "outputs": { "FinalColor": "View.Resolve" }
    })json";
    const auto bp = CompileText(json);
    EXPECT_EQ(bp.issues.size(), 0u) << IssuesToString(bp);
}

// A node type registered outside the engine (a module or package) declares its
// resource keys at registration: its references are validated, and the names it
// publishes are valid targets for downstream passes.
TEST(RenderPipelineCompiler, RegisteredResourceFieldsValidateModuleNodeTypes)
{
    RenderPipelineNodeRegistry reg = BuildRegistry();
    ASSERT_TRUE(reg.Register(
        "ModuleProducer", [] { return std::unique_ptr<IRenderPipelineNode>{}; }, true,
        RenderPipelineNodeResourceFields{.PublishKeys = {{"output", "ModuleOutput"}}}));
    ASSERT_TRUE(reg.Register(
        "ModuleConsumer", [] { return std::unique_ptr<IRenderPipelineNode>{}; }, true,
        RenderPipelineNodeResourceFields{.RefKeys = {"input"}}));

    const auto resolved = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ModuleFields",
      "passes": [
        { "id": "Producer", "type": "ModuleProducer" },
        { "id": "Consumer", "type": "ModuleConsumer", "input": "ModuleOutput" }
      ]
    })json", reg);
    EXPECT_EQ(CountSeverity(resolved, PipelineIssueSeverity::Error), 0) << IssuesToString(resolved);

    const auto unresolved = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "ModuleFields",
      "passes": [
        { "id": "Consumer", "type": "ModuleConsumer", "input": "MissingOutput" }
      ]
    })json", reg);
    EXPECT_TRUE(HasIssue(unresolved, PipelineIssueSeverity::Error,
                         "unresolvable resource reference 'MissingOutput'"))
        << IssuesToString(unresolved);
}

// ── Q4 shadow-node key rename: "ShadowMap" canonical, "CascadedShadowMap" alias ──
//
// The two keys must compile to the same blueprint (same accepted passes, same
// self-published ShadowData ref resolving cleanly, zero Errors); the ONLY
// difference is the legacy key earns a deprecation Warning nudging migration.

namespace
{
// A one-shadow-node doc parameterized by the type key under test. The node
// self-publishes "ShadowData" via its "buffer" field, so the ref resolves with
// no declared resource — isolating the type-key behavior from everything else.
std::string ShadowNodeDoc(const char* typeKey)
{
    return std::string(R"json({
      "schemaVersion": 2, "pipelineName": "ShadowKeyTest",
      "passes": [
        { "id": "Shadows", "type": ")json") +
           typeKey + R"json(", "buffer": "ShadowData" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
}
} // namespace

TEST(RenderPipelineCompiler, CanonicalShadowMapKeyCompilesCleanly)
{
    const auto bp = CompileText(ShadowNodeDoc("ShadowMap"));
    EXPECT_EQ(CountSeverity(bp, PipelineIssueSeverity::Error), 0) << IssuesToString(bp);
    EXPECT_EQ(bp.issues.size(), 0u) << IssuesToString(bp);
    ASSERT_EQ(bp.passes.size(), 2u) << IssuesToString(bp);
    EXPECT_EQ(bp.passes[0].type, "ShadowMap");
}

TEST(RenderPipelineCompiler, LegacyCascadedShadowMapKeyParsesIdenticallyButWarns)
{
    const auto canonical = CompileText(ShadowNodeDoc("ShadowMap"));
    const auto legacy = CompileText(ShadowNodeDoc("CascadedShadowMap"));

    // Alias parses + compiles like the canonical key: same accepted passes, no
    // "unknown pass type" and no unresolvable-ref Errors from the self-published
    // ShadowData buffer.
    EXPECT_EQ(CountSeverity(legacy, PipelineIssueSeverity::Error), 0) << IssuesToString(legacy);
    ASSERT_EQ(legacy.passes.size(), canonical.passes.size()) << IssuesToString(legacy);
    EXPECT_EQ(legacy.passes[0].type, "CascadedShadowMap");
    EXPECT_EQ(legacy.passes[1].type, canonical.passes[1].type);

    // The one and only difference is the deprecation nudge.
    EXPECT_TRUE(HasIssue(legacy, PipelineIssueSeverity::Warning,
                         "legacy node type key 'CascadedShadowMap'"))
        << IssuesToString(legacy);
    EXPECT_TRUE(HasIssue(legacy, PipelineIssueSeverity::Warning, "rename to 'ShadowMap'"))
        << IssuesToString(legacy);
    EXPECT_EQ(legacy.issues.size(), canonical.issues.size() + 1)
        << "alias should differ from canonical only by the deprecation warning"
        << IssuesToString(legacy);
    EXPECT_FALSE(HasIssue(canonical, PipelineIssueSeverity::Warning, "legacy node type key"))
        << IssuesToString(canonical);
}

// ── S2.2 constants block ──────────────────────────────────────────────────────

TEST(RenderPipelineCompiler, ConstantsParseCleanlyAndAreStored)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "constants": { "clusterTileSize": 32, "depthSlices": 24, "maxLightsPerCluster": 32 },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_EQ(bp.constants.size(), 3u);
    EXPECT_DOUBLE_EQ(bp.constants.at("clusterTileSize"), 32.0);
    EXPECT_DOUBLE_EQ(bp.constants.at("maxLightsPerCluster"), 32.0);
}

TEST(RenderPipelineCompiler, NonNumberConstantIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "constants": { "clusterTileSize": "thirtytwo" },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "must be a number")) << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, ReservedConstantNameIsError)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "constants": { "renderWidth": 100 },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_TRUE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error, "reserved extent identifier"))
        << IssuesToString(bp);
}

TEST(RenderPipelineCompiler, LocalSizeVariableShadowingConstantIsWarning)
{
    const std::string json = R"json({
      "schemaVersion": 2,
      "constants": { "depthSlices": 24 },
      "resources": {
        "Buf": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
                 "size": { "expression": "depthSlices * 4", "variables": { "depthSlices": 24 } } }
      },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bp = CompileText(json);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "shadows pipeline constant"))
        << IssuesToString(bp);
}

// The migration invariant: a size expression rewritten to reference constants
// evaluates to the same byte count the pre-migration literal form produced.
TEST(RenderPipelineCompiler, ConstantsFeedSizeExpressionsIdenticalToLiterals)
{
    const std::string literalJson = R"json({
      "schemaVersion": 2,
      "resources": {
        "ClusterBuffer": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
          "size": { "expression": "16 + clustersX * clustersY * depthSlices * clusterDataBytes",
            "variables": { "clusterDataBytes": 8, "clustersX": "ceil(renderWidth / 32)",
              "clustersY": "ceil(renderHeight / 32)", "depthSlices": 24 } } }
      },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const std::string constJson = R"json({
      "schemaVersion": 2,
      "constants": { "clusterTileSize": 32, "depthSlices": 24 },
      "resources": {
        "ClusterBuffer": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
          "size": { "expression": "16 + clustersX * clustersY * depthSlices * clusterDataBytes",
            "variables": { "clusterDataBytes": 8, "clustersX": "ceil(renderWidth / clusterTileSize)",
              "clustersY": "ceil(renderHeight / clusterTileSize)" } } }
      },
      "passes": [ { "id": "World", "type": "WorldRender" } ]
    })json";
    const auto bpLit = CompileText(literalJson);
    const auto bpConst = CompileText(constJson);
    EXPECT_FALSE(bpLit.HasErrors()) << IssuesToString(bpLit);
    EXPECT_FALSE(bpConst.HasErrors()) << IssuesToString(bpConst);
    // Hand value at 1920x1080: 16 + 60*34*24*8 = 391696.
    EXPECT_DOUBLE_EQ(EvalBufferSize(bpLit, "ClusterBuffer", 1920, 1080), 391696.0);
    EXPECT_DOUBLE_EQ(EvalBufferSize(bpConst, "ClusterBuffer", 1920, 1080), 391696.0);
}

// Every byte value: a name in a size expression starts with an ASCII letter or '_' and goes on with those and the
// ASCII digits. "<byte>z" reads one name only for a first byte of a name, and "a<byte>z" only for a byte inside one.
TEST(RenderPipelineCompiler, AnExpressionNameIsAsciiLettersDigitsAndUnderscore)
{
    constexpr double kNameValue = 7.0;
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const bool letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';

        const std::string first = std::string(1, c) + "z";
        const std::unordered_map<std::string, double> firstVars{{first, kNameValue}};
        double value = 0.0;
        EXPECT_EQ(Expr::EvalExpression(first, firstVars, value) && value == kNameValue, letter || c == '_') << byte;

        const std::string inner = std::string("a") + c + "z";
        const std::unordered_map<std::string, double> innerVars{{inner, kNameValue}};
        value = 0.0;
        EXPECT_EQ(Expr::EvalExpression(inner, innerVars, value) && value == kNameValue, letter || digit || c == '_')
            << byte;
    }
}

// The compiler copies each pass's scope from the registry entry. Frame-scope
// nodes (IBLGen, DDGIGen declare once per frame, not per view) pin that the
// registry the gate compiles against carries the runtime's registration data,
// not a stand-in that only knows the type names.
TEST(RenderPipelineCompilerFleet, PassScopeComesFromTheRuntimeRegistration)
{
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "Scope",
      "passes": [
        { "id": "IBL",   "type": "IBLGen" },
        { "id": "DDGI",  "type": "DDGIGen" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const auto bp = CompileText(json);
    ASSERT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    ASSERT_EQ(bp.passes.size(), 3u);
    EXPECT_FALSE(bp.passes[0].perView) << "IBLGen registers perView=false";
    EXPECT_FALSE(bp.passes[1].perView) << "DDGIGen registers perView=false";
    EXPECT_TRUE(bp.passes[2].perView) << "WorldRender registers perView=true";
}

// A depth prepass or world pass declared before ViewParamsUpload builds its binding table before the
// upload exists and binds the fallback view parameters (an identity projection, no TAAU mip bias)
// silently; the compiler refuses the order and names the fix. The fleet gate below holds every
// committed blueprint to it.
TEST(RenderPipelineCompiler, APassDeclaredBeforeViewParamsUploadIsRejected)
{
    const std::string misordered = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const auto bad = CompileText(misordered);
    EXPECT_TRUE(HasIssue(bad, PipelineIssueSeverity::Error, "move 'ViewParamsUpload' above it")) << IssuesToString(bad);

    const std::string ordered = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const auto good = CompileText(ordered);
    EXPECT_FALSE(HasIssue(good, PipelineIssueSeverity::Error, "ViewParamsUpload")) << IssuesToString(good);
}

// The passes that feed the camera depth prepass (the terrain upload, CBT terrain and the grass, whose
// depth-only heads the prepass draws from buffers they fill this frame) are declared ahead of the first
// DepthPrepass wherever a blueprint lists them. A game pipeline that lists them after the prepass
// still loads: the compiler moves them, keeps their order, and reports each move as a Warning that
// names the order to author. Nothing else moves.
TEST(RenderPipelineCompiler, PassesFeedingTheDepthPrepassAreDeclaredAheadOfIt)
{
    const std::string listedAfter = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "LightUpload", "type": "LightUpload" },
        { "id": "TerrainUpload", "type": "TerrainUpload" },
        { "id": "CBTTerrain", "type": "CBTRender" },
        { "id": "TerrainGrass", "type": "TerrainGrass" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const auto moved = CompileText(listedAfter);
    EXPECT_EQ(CountSeverity(moved, PipelineIssueSeverity::Error), 0) << IssuesToString(moved);
    std::vector<std::string> order;
    for (const auto& pass : moved.passes)
        order.push_back(pass.id);
    const std::vector<std::string> expected = {"ViewParamsUpload", "TerrainUpload", "CBTTerrain", "TerrainGrass",
                                               "DepthPrepass",     "LightUpload",   "World"};
    EXPECT_EQ(order, expected);
    for (const char* feeder : {"'TerrainUpload'", "'CBTTerrain'", "'TerrainGrass'"})
        EXPECT_TRUE(HasIssue(moved, PipelineIssueSeverity::Warning, std::string(feeder) + " (")) << feeder;
    // Each warning names the place to list the pass: between the pass authored above the prepass and the prepass.
    EXPECT_EQ(std::count_if(moved.issues.begin(), moved.issues.end(),
                            [](const PipelineIssue& issue)
                            {
                                return issue.severity == PipelineIssueSeverity::Warning &&
                                       issue.message.find("feeds the depth prepass") != std::string::npos;
                            }),
              3)
        << IssuesToString(moved);
    EXPECT_TRUE(HasIssue(moved, PipelineIssueSeverity::Warning,
                         "pass 'CBTTerrain' (CBTRender) feeds the depth prepass but is listed after DepthPrepass "
                         "'DepthPrepass', so the compiler declares it above 'DepthPrepass'. List it between "
                         "'ViewParamsUpload' and 'DepthPrepass' to clear this warning"))
        << IssuesToString(moved);

    const std::string listedAhead = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "TerrainUpload", "type": "TerrainUpload" },
        { "id": "CBTTerrain", "type": "CBTRender" },
        { "id": "TerrainGrass", "type": "TerrainGrass" },
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const auto ahead = CompileText(listedAhead);
    EXPECT_FALSE(HasIssue(ahead, PipelineIssueSeverity::Warning, "feeds the depth prepass")) << IssuesToString(ahead);
}

// ScatterB completes the view depth of an occlusion view, so an enabled DepthPrepass must come before it and each
// enabled DepthResolve and WorldRender after it. Another order is an error that names the move.
TEST(RenderPipelineCompiler, ScatterBMustFollowTheDepthPrepassAndPrecedeEachReaderOfTheDepth)
{
    const std::string prepass = R"json({ "id": "DepthPrepass", "type": "DepthPrepass" })json";
    const std::string recover = R"json({ "id": "HZBBuild", "type": "HZBBuild" },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2" }, { "id": "ScatterB", "type": "ScatterB" })json";
    const std::string resolve = R"json({ "id": "DepthResolve", "type": "DepthResolve" })json";
    const std::string world = R"json({ "id": "World", "type": "WorldRender" })json";
    const auto compile = [](std::initializer_list<std::string> passes)
    {
        std::string text = R"json({ "schemaVersion": 2, "pipelineName": "RecoverOrder", "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" })json";
        for (const std::string& pass : passes)
            text += ",\n        " + pass;
        return CompileText(text + " ] }");
    };

    const auto ordered = compile({prepass, recover, resolve, world});
    EXPECT_FALSE(ordered.HasErrors()) << IssuesToString(ordered);

    const auto afterWorld = compile({prepass, resolve, world, recover});
    for (const char* reader : {"DepthResolve", "World"})
        EXPECT_TRUE(HasIssue(afterWorld, PipelineIssueSeverity::Error,
                             std::string("pass '") + reader + "' reads the view depth before 'ScatterB' completes it"))
            << IssuesToString(afterWorld);
    EXPECT_TRUE(HasIssue(afterWorld, PipelineIssueSeverity::Error, "directly below the DepthPrepass pass"))
        << IssuesToString(afterWorld);

    const auto withoutPrepass = compile({recover, resolve, world});
    EXPECT_TRUE(HasIssue(withoutPrepass, PipelineIssueSeverity::Error, "add a DepthPrepass pass above the HZBBuild pass"))
        << IssuesToString(withoutPrepass);
}

// An enabled occlusion HZBBuild pass builds a pyramid that only OcclusionCullP2 reads. A blueprint
// that lists the build without an enabled OcclusionCullP2 reading its output after it gets a warning
// naming the pass and the fix. The nearest-depth reflection mode and disabled passes do not warn.
TEST(RenderPipelineCompiler, OcclusionHzbBuildRequiresAnEnabledOcclusionCullP2AfterIt)
{
    const auto lonely = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "LonelyHzb",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "HZBBuild", "type": "HZBBuild", "enabled": true }
      ]
    })json");
    EXPECT_FALSE(lonely.HasErrors()) << IssuesToString(lonely);
    EXPECT_TRUE(HasIssue(lonely, PipelineIssueSeverity::Warning,
                         "pass 'HZBBuild' builds the occlusion pyramid 'View.HZB'"))
        << IssuesToString(lonely);

    const auto disabledReader = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "DisabledReader",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "HZBBuild", "type": "HZBBuild", "enabled": true },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2", "enabled": false }
      ]
    })json");
    EXPECT_TRUE(HasIssue(disabledReader, PipelineIssueSeverity::Warning, "builds the occlusion pyramid 'View.HZB'"))
        << IssuesToString(disabledReader);

    const auto misordered = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "MisorderedHzb",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2", "enabled": true },
        { "id": "HZBBuild", "type": "HZBBuild", "enabled": true }
      ]
    })json");
    EXPECT_TRUE(HasIssue(misordered, PipelineIssueSeverity::Warning,
                         "pass 'HZBBuild' builds the occlusion pyramid 'View.HZB' after OcclusionCullP2 "
                         "'OcclusionCullP2', which cannot read it; move 'HZBBuild' above 'OcclusionCullP2'"))
        << IssuesToString(misordered);

    const auto paired = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "PairedHzb",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "HZBBuild", "type": "HZBBuild", "enabled": true },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2", "enabled": true }
      ]
    })json");
    EXPECT_FALSE(HasIssue(paired, PipelineIssueSeverity::Warning, "builds the occlusion pyramid"))
        << IssuesToString(paired);

    const auto customKeyPaired = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "CustomHzb",
      "resources": {
        "CustomHZB": { "kind": "Texture", "scope": "PerView", "format": "R32_FLOAT",
                       "usage": ["ShaderResource", "Storage"] }
      },
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "HZBBuild", "type": "HZBBuild", "output": "CustomHZB" },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2", "input": "CustomHZB" }
      ]
    })json");
    EXPECT_FALSE(HasIssue(customKeyPaired, PipelineIssueSeverity::Warning, "builds the occlusion pyramid"))
        << IssuesToString(customKeyPaired);

    const auto customKeyMismatch = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "CustomHzbMismatch",
      "resources": {
        "CustomHZB": { "kind": "Texture", "scope": "PerView", "format": "R32_FLOAT",
                       "usage": ["ShaderResource", "Storage"] }
      },
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "HZBBuild", "type": "HZBBuild", "output": "CustomHZB" },
        { "id": "OcclusionCullP2", "type": "OcclusionCullP2" }
      ]
    })json");
    EXPECT_TRUE(HasIssue(customKeyMismatch, PipelineIssueSeverity::Warning,
                         "builds the occlusion pyramid 'CustomHZB'"))
        << IssuesToString(customKeyMismatch);

    const auto nearestAndDisabled = CompileText(R"json({
      "schemaVersion": 2, "pipelineName": "NearestAndDisabledHzb",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload" },
        { "id": "World", "type": "WorldRender" },
        { "id": "ReflectionHiZ", "type": "HZBBuild", "reduce": "nearest" },
        { "id": "DisabledOcclusion", "type": "HZBBuild", "enabled": false }
      ]
    })json");
    EXPECT_FALSE(HasIssue(nearestAndDisabled, PipelineIssueSeverity::Warning, "builds the occlusion pyramid"))
        << IssuesToString(nearestAndDisabled);
}

// ── The export's check: no shipped blueprint stops an export ──────────────
// The export compiles the pipeline it ships without the project's code (AssetCollector::RenderPipelineShipError).
// GE_EXPORT_PIPELINE_ROOTS adds folders of a game's blueprints, separated by ';'.
TEST(RenderPipelineCompilerFleet, NoShippedBlueprintStopsAnExport)
{
#ifndef GE_RENDERER_REPO_ROOT
    FAIL() << "GE_RENDERER_REPO_ROOT must name the shipped blueprint source tree";
#else
    namespace fs = std::filesystem;
    const fs::path root = GE_RENDERER_REPO_ROOT;
    std::vector<fs::path> roots = {root / "Engine" / "Assets", root / "Tests" / "Projects",
                                   root / "Tests" / "EditorHarness", root / "Tools" / "Web",
                                   root / "Apps" / "WebLibrary" / "Assets"};
    if (const char* extra = std::getenv("GE_EXPORT_PIPELINE_ROOTS"))
    {
        std::stringstream list(extra);
        for (std::string folder; std::getline(list, folder, ';');)
            if (!folder.empty())
                roots.emplace_back(folder);
    }
    int checked = 0;
    std::chrono::steady_clock::duration spent{};
    for (const fs::path& folder : roots)
    {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec))
        {
            if (!it->is_regular_file(ec) || it->path().extension() != ".rendergraph" ||
                it->path().generic_string().find("/backups/") != std::string::npos)
                continue;
            for (const Rendering::ShaderSourceKind kind :
                 {Rendering::ShaderSourceKind::SpirV, Rendering::ShaderSourceKind::Wgsl})
            {
                const auto start = std::chrono::steady_clock::now();
                const std::string error =
                    AssetCollector::RenderPipelineShipError(it->path(), it->path().generic_string(), kind);
                spent += std::chrono::steady_clock::now() - start;
                ++checked;
                EXPECT_EQ(error, "");
            }
        }
    }
    std::cout << "[export-check] " << checked << " compile(s) in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(spent).count() << " ms\n";
    EXPECT_GT(checked, 0);
#endif
}

// ── The fleet gate: every repo blueprint compiles without Errors ──────────────

TEST(RenderPipelineCompilerFleet, AllRepoBlueprintsCompileWithoutErrors)
{
#ifndef GE_RENDERER_REPO_ROOT
    FAIL() << "GE_RENDERER_REPO_ROOT must name the shipped blueprint source tree";
#else
    namespace fs = std::filesystem;
    const fs::path root = GE_RENDERER_REPO_ROOT;
    const std::vector<fs::path> roots = {
        root / "Engine" / "Assets",
        root / "Tests" / "Projects",
        root / "Tests" / "EditorHarness",
        root / "Tools" / "Web",
        root / "Apps" / "WebLibrary" / "Assets",
    };

    const RenderPipelineNodeRegistry reg = BuildRegistry();
    RenderPipelineCompiler compiler;

    int fileCount = 0;
    int errorFiles = 0;
    int totalWarnings = 0;
    int legacyKeyWarnings = 0;
    int duplicatePublishWarnings = 0;
    int unreadOcclusionHzbWarnings = 0;

    for (const auto& r : roots)
    {
        std::error_code ec;
        ASSERT_TRUE(fs::is_directory(r, ec))
            << "Missing or unreadable shipped folder: " << r.generic_string()
            << " (" << ec.message() << ")";
        for (auto it = fs::recursive_directory_iterator(r, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
                break;
            if (!it->is_regular_file(ec) || it->path().extension() != ".rendergraph")
                continue;

            // Skip gitignored local snapshots: the integration-test harness writes
            // timestamped .rendergraph backups under a "backups" dir. The fleet gate
            // validates repo blueprints, not local cruft (which may carry pass types
            // already deleted from the repo).
            {
                bool inBackups = false;
                for (const auto& seg : it->path())
                    if (seg == "backups") { inBackups = true; break; }
                if (inBackups)
                    continue;
            }

            std::ifstream file(it->path(), std::ios::binary);
            std::ostringstream ss;
            ss << file.rdbuf();
            const std::string text = ss.str();
            if (text.empty())
                continue;

            ++fileCount;
            RenderPipelineAsset asset(GUID::Null(), it->path());
            Vector<uint8> data(text.begin(), text.end());
            asset.LoadFromData(data);
            const fs::path rel = fs::relative(it->path(), root, ec);
            // A pass that shaderSourceOverrides leaves out for one source kind changes what the other
            // passes read, so each graph compiles for every source kind it ships in.
            for (const Rendering::ShaderSourceKind sourceKind :
                 {Rendering::ShaderSourceKind::SpirV, Rendering::ShaderSourceKind::Wgsl})
            {
                const auto bp = compiler.Compile(asset, reg, sourceKind);
                const char* kindName = sourceKind == Rendering::ShaderSourceKind::Wgsl ? "wgsl" : "spirv";

                const int errs = CountSeverity(bp, PipelineIssueSeverity::Error);
                const int warns = CountSeverity(bp, PipelineIssueSeverity::Warning);
                totalWarnings += warns;
                for (const auto& iss : bp.issues)
                {
                    if (iss.severity != PipelineIssueSeverity::Warning)
                        continue;
                    if (iss.message.find("legacy node type key") != std::string::npos)
                        ++legacyKeyWarnings;
                    if (iss.message.find("is published by") != std::string::npos)
                        ++duplicatePublishWarnings;
                    if (iss.message.find("builds the occlusion pyramid") != std::string::npos)
                        ++unreadOcclusionHzbWarnings;
                }

                std::cout << "[fleet] " << rel.generic_string() << " (" << kindName << ") -> " << errs
                          << " error(s), " << warns << " warning(s)\n";
                for (const auto& iss : bp.issues)
                    std::cout << "        [" << (iss.severity == PipelineIssueSeverity::Error ? "ERROR" : "warn")
                              << "] " << iss.message << (iss.nodeId.empty() ? "" : (" (node " + iss.nodeId + ")"))
                              << "\n";

                if (errs > 0)
                {
                    ++errorFiles;
                    ADD_FAILURE() << rel.generic_string() << " (" << kindName << ") produced " << errs
                                  << " Error(s):" << IssuesToString(bp);
                }
            }
        }
    }

    std::cout << "[fleet] compiled " << fileCount << " blueprint(s); " << errorFiles
              << " with Errors; " << totalWarnings << " total warning(s); " << legacyKeyWarnings
              << " legacy-key warning(s); " << duplicatePublishWarnings
              << " duplicate-publish warning(s); " << unreadOcclusionHzbWarnings
              << " unread-occlusion-hzb warning(s)\n";
    EXPECT_GT(fileCount, 0) << "no .rendergraph files found under " << root.generic_string();
    EXPECT_EQ(errorFiles, 0);
    // Q4: every in-repo blueprint must be on the new "ShadowMap" key — no blueprint
    // may still trip the "CascadedShadowMap" legacy-alias deprecation warning.
    EXPECT_EQ(legacyKeyWarnings, 0)
        << legacyKeyWarnings << " blueprint(s) still use the legacy 'CascadedShadowMap' type key";
    // Q8: the fleet's duplicate-publish warnings were all disabled-pass or
    // ping-pong false positives, now narrowed out at the validator. A nonzero
    // count here means a blueprint has a genuine undeclared-name collision to fix.
    EXPECT_EQ(duplicatePublishWarnings, 0)
        << duplicatePublishWarnings << " blueprint(s) publish an undeclared name from >1 enabled pass";
    // Every blueprint that builds an occlusion HZB pyramid pairs it with an enabled OcclusionCullP2 reader.
    EXPECT_EQ(unreadOcclusionHzbWarnings, 0)
        << unreadOcclusionHzbWarnings << " blueprint(s) build an occlusion HZB pyramid with no OcclusionCullP2 reader";
#endif
}

// A project that names no pipeline draws the engine's. The editor resolves kEngineStandInPath with
// the project root first, so a project file at that path replaces the engine's pipeline.
TEST(RenderPipelineCompilerFleet, HarnessContentProjectCarriesNoPipelineAtTheEngineStandInPath)
{
#ifndef GE_RENDERER_REPO_ROOT
    FAIL() << "GE_RENDERER_REPO_ROOT must name the shipped blueprint source tree";
#else
    namespace fs = std::filesystem;
    const fs::path assets = fs::path(GE_RENDERER_REPO_ROOT) / "Tests/EditorHarness/rg2-gate1-content/Assets";
    std::error_code ec;
    ASSERT_TRUE(fs::is_directory(assets, ec)) << "missing harness project assets: " << assets.generic_string();
    const fs::path standIn =
        assets / fs::path(GameEngine::Engine::Renderer::FrameOrchestrator::kEngineStandInPath);
    EXPECT_FALSE(fs::exists(standIn, ec))
        << standIn.generic_string() << " replaces the engine's pipeline for this project; delete it";
#endif
}

// ── S2.5 PipelineCompileReport retention ──────────────────────────────────────
//
// These exercise the recording logic FrameOrchestrator::EnsureActiveRenderPipeline
// Blueprint drives at its compile/load sites. Driving the orchestrator's swap
// decision itself needs a live EngineCore + AssetManager fixture (not reachable
// here without an editor boot), so the "active pipeline stays last-good on
// reject" behavior is asserted indirectly: report.Rejected is the exact flag the
// orchestrator gates its blueprint swap on (m_ActiveRenderPipelineLastCompile
// HadErrors = bp.HasErrors(), unchanged by this work), and the whole-pipeline
// path is runtime-verified in the S2.5 editor gate. The recording logic itself
// is fully covered below.
namespace
{
using GameEngine::Engine::Renderer::PipelineCompileReport;

RenderPipelineBlueprint CompileWarningDoc()
{
    // Duplicate output name => a Warning, no Error (accept-with-warnings).
    const std::string json = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg", "output": "DupTarget" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg", "output": "DupTarget" }
      ]
    })json";
    return CompileText(json);
}

RenderPipelineBlueprint CompileErrorDoc()
{
    // Unknown pipeline output ref => an Error (rejected compile).
    const std::string json = R"json({
      "schemaVersion": 2, "pipelineName": "T",
      "passes": [ { "id": "World", "type": "WorldRender" } ],
      "outputs": { "FinalColor": "View.Nonexistent" }
    })json";
    return CompileText(json);
}
} // namespace

TEST(PipelineCompileReport, AcceptWithWarningsKeepsWarningsNotRejected)
{
    const RenderPipelineBlueprint bp = CompileWarningDoc();
    ASSERT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    ASSERT_GT(bp.issues.size(), 0u) << "expected at least one warning";

    PipelineCompileReport report;
    report.RecordCompile(bp, std::filesystem::path("Test/Warn.rendergraph"), 0x1234u,
                         /*fallback=*/false, /*awaitsModules=*/false);

    EXPECT_FALSE(report.Rejected);
    EXPECT_FALSE(report.FallbackCompile);
    EXPECT_TRUE(report.LoadFailureReason.empty());
    EXPECT_EQ(report.Issues.size(), bp.issues.size());
    EXPECT_EQ(report.SourceHash, 0x1234u);
    EXPECT_GT(report.Generation, 0u);
}

TEST(PipelineCompileReport, RejectSetsRejectedFlag)
{
    const RenderPipelineBlueprint bp = CompileErrorDoc();
    ASSERT_TRUE(bp.HasErrors()) << IssuesToString(bp);

    PipelineCompileReport report;
    report.RecordCompile(bp, std::filesystem::path("Test/Bad.rendergraph"), 0x9999u,
                         /*fallback=*/false, /*awaitsModules=*/false);

    // Rejected == true is the flag the orchestrator gates its blueprint swap on,
    // so recording it maps 1:1 to "the last-good pipeline is kept".
    EXPECT_TRUE(report.Rejected);
    EXPECT_FALSE(report.FallbackCompile);
    EXPECT_TRUE(report.LoadFailureReason.empty());
    EXPECT_GT(report.Generation, 0u);
}

TEST(PipelineCompileReport, FallbackCompileErrorMarksFallback)
{
    const RenderPipelineBlueprint bp = CompileErrorDoc();
    ASSERT_TRUE(bp.HasErrors()) << IssuesToString(bp);

    PipelineCompileReport report;
    report.RecordCompile(bp, std::filesystem::path("RenderPipelines/ForwardPlus.rendergraph"),
                         0x55u, /*fallback=*/true, /*awaitsModules=*/false);

    EXPECT_TRUE(report.Rejected);
    EXPECT_TRUE(report.FallbackCompile);
    EXPECT_GT(report.Generation, 0u);
}

TEST(PipelineCompileReport, RejectionIsLoggedOnceWhileAFallbackIsRecordedBetweenAttempts)
{
    // While a fallback stands in, the frame loop retries the rejected request
    // every frame and records the fallback's compile in between.
    RenderPipelineBlueprint requested;
    requested.issues.push_back({PipelineIssueSeverity::Error,
                                "shaderPkg 'project:Shaders/refused_version.shaderpkg' has version 1",
                                "Custom"});
    for (const bool fallbackRejected : {false, true})
    {
        RenderPipelineBlueprint fallback;
        if (fallbackRejected)
            fallback.issues.push_back({PipelineIssueSeverity::Error,
                                       "shaderPkg 'Shaders/refused_fallback.shaderpkg' has version 1",
                                       "Tonemap"});
        PipelineCompileReport report;
        std::vector<std::string> errors;
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        for (int frame = 0; frame < 5; ++frame)
        {
            report.RecordCompile(requested, "RenderPipelines/RejectedVersion.rendergraph", 17, false, false);
            report.RecordCompile(fallback, "RenderPipelines/ForwardPlus.rendergraph", 42, true, false);
        }
        Logger::Log::Flush();
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_version.shaderpkg"), 1u)
            << "fallback rejected: " << fallbackRejected;
        const std::string requestedLine =
            GameEngine::TestLog::FirstLineContaining(errors, "refused_version.shaderpkg");
        EXPECT_NE(requestedLine.find("'RenderPipelines/RejectedVersion.rendergraph' was rejected:"),
                  std::string::npos) << requestedLine;
        EXPECT_NE(requestedLine.find("(node 'Custom')"), std::string::npos) << requestedLine;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_fallback.shaderpkg"),
                  fallbackRejected ? 1u : 0u);
        if (fallbackRejected)
        {
            const std::string fallbackLine =
                GameEngine::TestLog::FirstLineContaining(errors, "refused_fallback.shaderpkg");
            EXPECT_NE(fallbackLine.find("'RenderPipelines/ForwardPlus.rendergraph' was rejected as a fallback:"),
                      std::string::npos) << fallbackLine;
            EXPECT_NE(fallbackLine.find("(node 'Tonemap')"), std::string::npos) << fallbackLine;
        }

        // A compile in between is a new outcome, so the same rejection afterwards logs again.
        report.RecordCompile(RenderPipelineBlueprint{}, "RenderPipelines/RejectedVersion.rendergraph", 18, false, false);
        report.RecordCompile(requested, "RenderPipelines/RejectedVersion.rendergraph", 17, false, false);
        Logger::Log::Flush();
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_version.shaderpkg"), 2u);
    }
}

TEST(PipelineCompileReport, FallbackRejectionLogsAgainAfterTheRequestCompiled)
{
    // X is requested and rejected, and the ForwardPlus fallback is rejected too, so
    // the built-in default runs. The user selects Y, which compiles, then selects X
    // again: both rejections are news again, the fallback's included.
    RenderPipelineBlueprint requested;
    requested.issues.push_back({PipelineIssueSeverity::Error,
                                "shaderPkg 'project:Shaders/refused_version.shaderpkg' has version 1",
                                "Custom"});
    RenderPipelineBlueprint fallback;
    fallback.issues.push_back({PipelineIssueSeverity::Error,
                               "shaderPkg 'Shaders/refused_fallback.shaderpkg' has version 1",
                               "Tonemap"});
    PipelineCompileReport report;
    std::vector<std::string> errors;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    report.RecordCompile(requested, "RenderPipelines/X.rendergraph", 17, false, /*awaitsModules=*/false);
    report.RecordCompile(fallback, "RenderPipelines/ForwardPlus.rendergraph", 42, true, /*awaitsModules=*/false);
    report.RecordCompile(RenderPipelineBlueprint{}, "RenderPipelines/Y.rendergraph", 5, false, /*awaitsModules=*/false);
    report.RecordCompile(requested, "RenderPipelines/X.rendergraph", 17, false, /*awaitsModules=*/false);
    report.RecordCompile(fallback, "RenderPipelines/ForwardPlus.rendergraph", 42, true, /*awaitsModules=*/false);
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_version.shaderpkg"), 2u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_fallback.shaderpkg"), 2u)
        << "the second episode's fallback rejection must be named";
}

TEST(PipelineCompileReport, RejectionLogsAgainAfterTheRequestFailedToLoad)
{
    RenderPipelineBlueprint requested;
    requested.issues.push_back({PipelineIssueSeverity::Error,
                                "shaderPkg 'project:Shaders/refused_version.shaderpkg' has version 1",
                                "Custom"});
    PipelineCompileReport report;
    std::vector<std::string> errors;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    report.RecordCompile(requested, "RenderPipelines/X.rendergraph", 17, false, /*awaitsModules=*/false);
    report.RecordLoadFailure("RenderPipelines/X.rendergraph", "failed to parse/load");
    report.RecordCompile(requested, "RenderPipelines/X.rendergraph", 17, false, /*awaitsModules=*/false);
    Logger::Log::Flush();
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "refused_version.shaderpkg"), 2u)
        << "a load failure in between is a new outcome";
}

// The warning for a pass that feeds the depth prepass but is listed after it is logged, so a Player (which
// has no Render Graph panel) reports it too, and it is logged once per graph: not again when the same graph's
// outcome changes around it (another issue comes and goes while the project's scripts load, a fallback is
// recorded in between, the file is saved with the same order), but once for each other graph that lists a
// feeder late, and again for a graph whose order was fixed and then broken.
TEST(PipelineCompileReport, TheDepthPrepassFeederWarningIsLoggedOncePerSource)
{
    const std::string listedAfter = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "TerrainUpload", "type": "TerrainUpload" },
        { "id": "CBTTerrain", "type": "CBTRender" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const std::string listedAhead = R"json({
      "schemaVersion": 2, "pipelineName": "Order",
      "passes": [
        { "id": "ViewParamsUpload", "type": "ViewParamsUpload", "buffer": "ViewParams" },
        { "id": "TerrainUpload", "type": "TerrainUpload" },
        { "id": "CBTTerrain", "type": "CBTRender" },
        { "id": "DepthPrepass", "type": "DepthPrepass" },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    const RenderPipelineBlueprint moved = CompileText(listedAfter);
    const RenderPipelineBlueprint ahead = CompileText(listedAhead);
    ASSERT_FALSE(moved.HasErrors()) << IssuesToString(moved);
    ASSERT_FALSE(ahead.HasErrors()) << IssuesToString(ahead);
    ASSERT_TRUE(HasIssue(moved, PipelineIssueSeverity::Warning, "feeds the depth prepass")) << IssuesToString(moved);
    ASSERT_FALSE(HasIssue(ahead, PipelineIssueSeverity::Warning, "feeds the depth prepass")) << IssuesToString(ahead);
    // The same graph while a script pass waits: one more issue, so a new outcome for the report.
    RenderPipelineBlueprint movedWhileScriptsLoad = moved;
    movedWhileScriptsLoad.issues.push_back(
        {PipelineIssueSeverity::Info, "pass 'Custom' waits for the project's scripts", "Custom"});
    const RenderPipelineBlueprint fallback = CompileWarningDoc();

    PipelineCompileReport report;
    std::vector<std::string> warnings;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    Logger::Log::Warning("feeder-warning capture is live");
    const auto feederLines = [&warnings](std::string_view graph)
    {
        Logger::Log::Flush();
        return std::count_if(warnings.begin(), warnings.end(),
                             [graph](const std::string& line)
                             {
                                 return line.find("feeds the depth prepass") != std::string::npos &&
                                        line.find(graph) != std::string::npos;
                             });
    };

    for (int frame = 0; frame < 3; ++frame)
    {
        report.RecordCompile(moved, "RenderPipelines/Game.rendergraph", 7, false, /*awaitsModules=*/false);
        report.RecordCompile(movedWhileScriptsLoad, "RenderPipelines/Game.rendergraph", 7, false, /*awaitsModules=*/false);
        report.RecordCompile(fallback, "RenderPipelines/ForwardPlus.rendergraph", 42, true, /*awaitsModules=*/false);
    }
    report.RecordCompile(moved, "RenderPipelines/Game.rendergraph", 8, false, /*awaitsModules=*/false);
    Logger::Log::Flush();
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, "feeder-warning capture is live"), 1u);
    EXPECT_EQ(feederLines("'RenderPipelines/Game.rendergraph'"), 2) << "one line for each of the two moved passes";
    const std::string cbtLine = GameEngine::TestLog::FirstLineContaining(warnings, "pass 'CBTTerrain' (CBTRender)");
    EXPECT_NE(cbtLine.find("RenderPipeline 'RenderPipelines/Game.rendergraph': pass 'CBTTerrain' (CBTRender) feeds "
                           "the depth prepass but is listed after DepthPrepass 'DepthPrepass', so the compiler "
                           "declares it above 'DepthPrepass'. List it between 'ViewParamsUpload' and "
                           "'DepthPrepass' to clear this warning"),
              std::string::npos)
        << cbtLine;
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(warnings, "ForwardPlus.rendergraph"), 0u)
        << "the stand-in's other warnings are not logged";

    report.RecordCompile(moved, "RenderPipelines/Other.rendergraph", 9, false, /*awaitsModules=*/false);
    EXPECT_EQ(feederLines("'RenderPipelines/Other.rendergraph'"), 2) << "another graph is another source";

    report.RecordCompile(ahead, "RenderPipelines/Game.rendergraph", 10, false, /*awaitsModules=*/false);
    report.RecordCompile(moved, "RenderPipelines/Game.rendergraph", 11, false, /*awaitsModules=*/false);
    EXPECT_EQ(feederLines("'RenderPipelines/Game.rendergraph'"), 4) << "fixed, then listed late again";
}

TEST(PipelineCompileReport, LoadFailureSetsReasonNotRejected)
{
    PipelineCompileReport report;
    report.RecordLoadFailure(std::filesystem::path("Test/Missing.rendergraph"),
                             "failed to parse/load");

    EXPECT_FALSE(report.Rejected);
    EXPECT_FALSE(report.FallbackCompile);
    EXPECT_TRUE(report.Issues.empty());
    EXPECT_EQ(report.LoadFailureReason, "failed to parse/load");
    EXPECT_GT(report.Generation, 0u);
}

TEST(PipelineCompileReport, RecordingIsIdempotentOnGeneration)
{
    const RenderPipelineBlueprint bp = CompileWarningDoc();
    PipelineCompileReport report;
    report.RecordCompile(bp, std::filesystem::path("Test/Warn.rendergraph"), 0x1234u, false, /*awaitsModules=*/false);
    const uint64_t gen = report.Generation;
    // The same outcome recorded again (a transient fallback recompiles every
    // frame) must not advance the panel's refresh key.
    report.RecordCompile(bp, std::filesystem::path("Test/Warn.rendergraph"), 0x1234u, false, /*awaitsModules=*/false);
    EXPECT_EQ(report.Generation, gen);
}

TEST(PipelineCompileReport, RecompileClearsPriorLoadFailure)
{
    PipelineCompileReport report;
    report.RecordLoadFailure(std::filesystem::path("Test/Missing.rendergraph"), "asset returned null");
    ASSERT_FALSE(report.LoadFailureReason.empty());

    const RenderPipelineBlueprint bp = CompileWarningDoc();
    report.RecordCompile(bp, std::filesystem::path("Test/Missing.rendergraph"), 0x1u, false, /*awaitsModules=*/false);
    EXPECT_TRUE(report.LoadFailureReason.empty());
    EXPECT_FALSE(report.Rejected);
}


namespace
{
RenderPipelineBlueprint CompileForShaderSource(const nlohmann::json& document,
                                               Rendering::ShaderSourceKind sourceKind)
{
    const std::string text = document.dump();
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("source-variants.rendergraph"));
    const Vector<uint8> bytes(text.begin(), text.end());
    asset.LoadFromData(bytes);
    return RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), sourceKind);
}
}

// The frame orchestrator applies a pipeline again only when its content hash changes.
TEST(RenderPipelineCompiler, AnEditOfThePipelineTextThatKeepsItsLengthChangesTheContentHash)
{
    auto document = nlohmann::json::parse(R"json({ "schemaVersion": 2, "passes": [
        { "id": "CopyA", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uSrc": "View.Color" }, "output": "View.Resolve" } ] })json");
    const auto before = CompileForShaderSource(document, Rendering::ShaderSourceKind::SpirV);
    document["passes"][0]["id"] = "CopyB";
    const auto after = CompileForShaderSource(document, Rendering::ShaderSourceKind::SpirV);
    EXPECT_NE(before.contentHash, after.contentHash) << "the hash does not read the pipeline's text";
}

TEST(RenderPipelineCompiler, ShaderSourceOverridesResolveBeforeValidation)
{
    const auto document = nlohmann::json::parse(R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "NativeBake", "type": "ComputeShader", "shaderPkg": "native-only.shaderpkg",
          "shaderSourceOverrides": { "wgsl": null } },
        { "id": "Copy", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uSrc": "View.Color" }, "output": "View.Resolve",
          "shaderSourceOverrides": { "wgsl": { "inputs": { "uSrc": "View.Unknown" } } } }
      ]
    })json");
    const auto native = CompileForShaderSource(document, Rendering::ShaderSourceKind::SpirV);
    const auto web = CompileForShaderSource(document, Rendering::ShaderSourceKind::Wgsl);
    ASSERT_EQ(native.passes.size(), 2u);
    ASSERT_EQ(web.passes.size(), 1u);
    EXPECT_EQ(web.passes.front().id, "Copy");
    EXPECT_FALSE(HasIssue(native, PipelineIssueSeverity::Error, "View.Unknown"));
    EXPECT_TRUE(HasIssue(web, PipelineIssueSeverity::Error, "View.Unknown"));
    EXPECT_FALSE(HasIssue(web, PipelineIssueSeverity::Error, "native-only.shaderpkg"));
    EXPECT_NE(native.contentHash, web.contentHash);
    const auto pass = nlohmann::json::parse(web.passes.front().passJson);
    EXPECT_FALSE(pass.contains("shaderSourceOverrides"));
    EXPECT_EQ(pass.at("output"), "View.Resolve");
}

TEST(RenderPipelineCompiler, ShaderSourceOverridesRejectMalformedVariants)
{
    for (const auto& invalid : {R"(false)", R"({"web": {}})", R"({"wgsl": []})",
                                R"({"spirv": "wrong"})"})
    {
        nlohmann::json document = {
            {"schemaVersion", 2},
            {"passes", {{{"id", "World"}, {"type", "WorldRender"},
                          {"shaderSourceOverrides", nlohmann::json::parse(invalid)}}}}};
        for (auto source : {Rendering::ShaderSourceKind::SpirV, Rendering::ShaderSourceKind::Wgsl})
        {
            const auto blueprint = CompileForShaderSource(document, source);
            EXPECT_TRUE(HasIssue(blueprint, PipelineIssueSeverity::Error, "shaderSourceOverrides"))
                << invalid;
        }
    }
}

TEST(RenderPipelineCompiler, InputGatesWarnUnlessAnInputIsGatedOnASettingsGate)
{
    struct Case
    {
        const char* Label;
        nlohmann::json Gates;
        bool Warns;
    };
    const Case cases[] = {
        {"a settings gate on a declared input", {{"uSrc", "bloomScatteringActive"}}, false},
        {"misspelt gate", {{"uSrc", "bloomScaterringActive"}}, true},
        {"value field as gate", {{"uSrc", "bloomOctaves"}}, true},
        {"misspelt input", {{"uSrcc", "bloomScatteringActive"}}, true},
        {"non-string gate", {{"uSrc", 5}}, true},
    };
    for (const Case& c : cases)
    {
        nlohmann::json document = nlohmann::json::parse(R"json({
          "schemaVersion": 2,
          "passes": [
            { "id": "Combine", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
              "inputs": { "uSrc": "View.Color" }, "output": "View.Resolve" }
          ]
        })json");
        document["passes"][0]["inputGates"] = c.Gates;
        const auto blueprint = CompileForShaderSource(document, Rendering::ShaderSourceKind::SpirV);
        EXPECT_EQ(HasIssue(blueprint, PipelineIssueSeverity::Warning, "inputGates"), c.Warns)
            << c.Label << ": " << IssuesToString(blueprint);
    }
}

TEST(RenderPipelineCompiler, ForwardPlusCloudPassesMatchCookedShaderSource)
{
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                      "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph";
    std::ifstream stream(path);
    ASSERT_TRUE(stream.is_open()) << path;
    const auto document = nlohmann::json::parse(stream);
    // The march draws one pixel of each 2x2 block; the resolve puts the view together from them.
    EXPECT_EQ(document.at("resources").at("CloudMarch").at("extent").at("scale"), nlohmann::json::array({0.5, 0.5}));
    EXPECT_FALSE(document.at("resources").at("CloudResolve").contains("extent"));
    for (auto source : {Rendering::ShaderSourceKind::SpirV, Rendering::ShaderSourceKind::Wgsl})
    {
        const auto blueprint = CompileForShaderSource(document, source);
        size_t normalizers = 0;
        bool foundMarch = false;
        for (const auto& pass : blueprint.passes)
        {
            if (pass.id == "CloudShapeNoiseNormalize" || pass.id == "CloudDetailNoiseNormalize")
                ++normalizers;
            if (pass.id == "VolumetricCloudsMarch")
            {
                foundMarch = true;
                const auto node = nlohmann::json::parse(pass.passJson);
                EXPECT_EQ(node.at("buffers").contains("ShapeNoiseMinMax"),
                          source == Rendering::ShaderSourceKind::Wgsl);
                EXPECT_EQ(node.at("buffers").contains("DetailNoiseMinMax"),
                          source == Rendering::ShaderSourceKind::Wgsl);
                EXPECT_EQ(node.at("buffers").at("ViewParams"), "ViewParams");
            }
        }
        EXPECT_TRUE(foundMarch);
        EXPECT_EQ(normalizers, source == Rendering::ShaderSourceKind::SpirV ? 2u : 0u);
    }
}

// A pass type no loaded scripts register is refused with the fix: build the scripts, install the
// package, or remove the node.
TEST(RenderPipelineCompiler, AnUnknownPassTypeIsRefusedWithTheFix)
{
    const auto bp = CompileText(ShadowNodeDoc("MissionFog"));
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Error,
                         "unknown pass type 'MissionFog' (node 'Shadows'): no loaded scripts register it; build the "
                         "scripts or install the package that provides it, or remove the node."))
        << IssuesToString(bp);
}

// While the project's scripts build, a pass of an unknown type waits: the rest of the graph
// compiles without it, the pass is listed as pending, and the blueprint differs from the full one.
TEST(RenderPipelineCompiler, AnUnknownPassTypeWaitsForTheScriptsWhileTheyBuild)
{
    const std::string json = ShadowNodeDoc("MissionFog");
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("test.rendergraph"));
    Vector<uint8> data(json.begin(), json.end());
    asset.LoadFromData(data);
    const RenderPipelineNodeRegistry registry = BuildRegistry();
    const auto waiting = RenderPipelineCompiler{}.Compile(asset, registry, Rendering::ShaderSourceKind::SpirV,
                                                          UnknownPassTypes::PendingScripts);
    EXPECT_FALSE(waiting.HasErrors()) << IssuesToString(waiting);
    ASSERT_EQ(waiting.passes.size(), 1u) << IssuesToString(waiting);
    EXPECT_EQ(waiting.passes[0].id, "World");
    ASSERT_EQ(waiting.issues.size(), 1u) << IssuesToString(waiting);
    EXPECT_EQ(waiting.issues[0].severity, PipelineIssueSeverity::Info);
    EXPECT_EQ(waiting.issues[0].code, PipelineIssueCode::PendingScriptPass);
    EXPECT_EQ(waiting.issues[0].nodeId, "Shadows");

    const auto refused = RenderPipelineCompiler{}.Compile(asset, registry);
    EXPECT_TRUE(refused.HasErrors());
    EXPECT_NE(waiting.contentHash, refused.contentHash) << "the graph without its waiting pass hashes as the full one";
}

namespace
{
RenderPipelineBlueprint CompileWhileScriptsBuild(const std::string& json)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("test.rendergraph"));
    Vector<uint8> data(json.begin(), json.end());
    asset.LoadFromData(data);
    return RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                            UnknownPassTypes::PendingScripts);
}

const PipelineIssue* IssueFor(const RenderPipelineBlueprint& bp, PipelineIssueCode code, const std::string& nodeId)
{
    for (const auto& issue : bp.issues)
        if (issue.code == code && issue.nodeId == nodeId)
            return &issue;
    return nullptr;
}

// A waiting pass that names FogParams, a kept compute pass that binds it with `usage`, and a reader.
RenderPipelineBlueprint CompileWaitingFogWithComputeUsage(const std::string& usage)
{
    return CompileWhileScriptsBuild(R"json({
      "schemaVersion": 2,
      "resources": { "FogParams": { "kind": "Buffer", "memoryUsage": "DeviceLocal", "usage": ["Storage"],
                                    "size": { "bytes": 64 } } },
      "passes": [
        { "id": "Fog", "type": "MissionFog", "buffer": "FogParams" },
        { "id": "Bake", "type": "ComputeShader", "shaderPkg": "bake.shaderpkg",
          "dispatch": { "x": 1, "y": 1, "z": 1 }, "buffers": { "uFog": "FogParams" },
          "bufferUsages": { "uFog": ")json" + usage + R"json(" } },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uScene": "View.Color" }, "buffers": { "uFog": "FogParams" }, "output": "View.Resolve" }
      ]
    })json");
}
} // namespace

// A pass that reads a resource only a waiting script pass writes waits with it: drawn, it would read
// a texture nothing wrote. The report names it and the pass it waits on; the rest still compiles.
TEST(RenderPipelineCompiler, APassThatReadsAWaitingPassWaitsWithIt)
{
    const auto bp = CompileWhileScriptsBuild(R"json({
      "schemaVersion": 2,
      "resources": { "FogColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "World", "type": "WorldRender" },
        { "id": "Fog",  "type": "MissionFog", "output": "FogColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uFog": "FogColor" }, "output": "View.Resolve" }
      ]
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    ASSERT_EQ(bp.passes.size(), 1u) << IssuesToString(bp);
    EXPECT_EQ(bp.passes[0].id, "World");
    EXPECT_NE(IssueFor(bp, PipelineIssueCode::PendingScriptPass, "Fog"), nullptr) << IssuesToString(bp);
    const PipelineIssue* reader = IssueFor(bp, PipelineIssueCode::PendingScriptReader, "Composite");
    ASSERT_NE(reader, nullptr) << "the reader of the waiting pass's output still draws: " << IssuesToString(bp);
    EXPECT_NE(reader->message.find("'Fog'"), std::string::npos) << reader->message;
    EXPECT_EQ(IssueFor(bp, PipelineIssueCode::PendingScriptOutput, "Fog"), nullptr);
}

// A kept pass that writes the resource before the reader reads it supplies it this frame, so the
// reader draws; a kept writer after the reader does not, so the reader waits.
TEST(RenderPipelineCompiler, AKeptWriterBeforeTheReaderLetsItDraw)
{
    const auto writeFirst = CompileWhileScriptsBuild(R"json({
      "schemaVersion": 2,
      "resources": { "FogColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "FogColor" },
        { "id": "Fog",  "type": "MissionFog", "output": "FogColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uFog": "FogColor" }, "output": "View.Resolve" }
      ]
    })json");
    EXPECT_EQ(IssueFor(writeFirst, PipelineIssueCode::PendingScriptReader, "Composite"), nullptr)
        << IssuesToString(writeFirst);

    const auto writeAfter = CompileWhileScriptsBuild(R"json({
      "schemaVersion": 2,
      "resources": { "FogColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "Fog",  "type": "MissionFog", "output": "FogColor" },
        { "id": "Composite", "type": "FullscreenShader", "shaderPkg": "copy.shaderpkg",
          "inputs": { "uFog": "FogColor" }, "output": "View.Resolve" },
        { "id": "World", "type": "WorldRender", "colorResolveTarget": "FogColor" }
      ]
    })json");
    EXPECT_NE(IssueFor(writeAfter, PipelineIssueCode::PendingScriptReader, "Composite"), nullptr)
        << IssuesToString(writeAfter);
}

// A kept compute pass that stores the buffer before the reader supplies it this frame, so the reader
// draws and the store is not a read that waits; a kept pass that only reads the buffer supplies
// nothing, so its reader waits with the waiting pass.
TEST(RenderPipelineCompiler, AKeptComputePassThatStoresTheBufferLetsItsReaderDraw)
{
    const auto stored = CompileWaitingFogWithComputeUsage("StorageWrite");
    EXPECT_FALSE(stored.HasErrors()) << IssuesToString(stored);
    EXPECT_EQ(IssueFor(stored, PipelineIssueCode::PendingScriptReader, "Bake"), nullptr) << IssuesToString(stored);
    EXPECT_EQ(IssueFor(stored, PipelineIssueCode::PendingScriptReader, "Composite"), nullptr)
        << IssuesToString(stored);

    const auto readOnly = CompileWaitingFogWithComputeUsage("StorageRead");
    EXPECT_NE(IssueFor(readOnly, PipelineIssueCode::PendingScriptReader, "Composite"), nullptr)
        << IssuesToString(readOnly);
}

// When the pipeline's output itself comes from a waiting pass, nothing of the request can draw:
// the compile says so, and the request is not applied while the scripts build.
TEST(RenderPipelineCompiler, AnOutputFromAWaitingPassLeavesNothingToDraw)
{
    const auto bp = CompileWhileScriptsBuild(R"json({
      "schemaVersion": 2,
      "resources": { "FogColor": { "kind": "Texture", "format": "RGBA8_UNORM" } },
      "passes": [
        { "id": "World", "type": "WorldRender" },
        { "id": "Fog",  "type": "MissionFog", "output": "FogColor" }
      ],
      "outputs": { "FinalColor": "FogColor" }
    })json");
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_NE(IssueFor(bp, PipelineIssueCode::PendingScriptOutput, "Fog"), nullptr) << IssuesToString(bp);
}

// ── Shader package reflection: one read per compile, and the preload store ──

namespace
{
using GameEngine::Engine::Renderer::FrameOrchestrator;
using GameEngine::Engine::Renderer::FrameOrchestratorTestAccess;

constexpr const char* kReflectionPackage = "ge_reflection_store_test.shaderpkg";
int s_ReflectionPackageLookups = 0;

// The temp directory of this process's staged packages: two suite processes never share a file.
std::filesystem::path ReflectionPackageDirectory()
{
    return std::filesystem::temp_directory_path() /
           ("ge_reflection_store_" + std::to_string(GameEngine::Platform::GetCurrentProcessId()));
}

// Resolves relative shader paths into ReflectionPackageDirectory and counts the lookups of
// kReflectionPackage: every disk read of a relative package resolves its path once.
std::filesystem::path CountingShaderPathResolver(const std::filesystem::path& relativePath)
{
    if (relativePath.filename() == kReflectionPackage)
        ++s_ReflectionPackageLookups;
    return ReflectionPackageDirectory() / relativePath.filename();
}

// Stages kReflectionPackage (push-constant member "goodKey", set-0 binding "uGood") and installs the
// counting resolver; the previous resolver comes back on every exit path.
class ShaderPackageReflectionTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        using namespace GameEngine::Rendering;
        m_PreviousResolver = Utils::GetShaderPathResolver();
        Utils::SetShaderPathResolver(&CountingShaderPathResolver);

        Member goodMember;
        goodMember.Name = "goodKey";
        goodMember.Size = 4;
        PushConstantRangeMeta pushConstants;
        pushConstants.Name = "pc";
        pushConstants.Block.Members.push_back(goodMember);
        pushConstants.Block.Size = 4;
        pushConstants.Size = 4;
        DescriptorBindingMeta binding;
        binding.Binding = 0;
        binding.Name = "uGood";
        binding.Type = ShaderMetaBindingType::kCombinedImageSampler;
        DescriptorSetMeta set0;
        set0.Set = 0;
        set0.Bindings.push_back(binding);
        m_Meta.Version = 1;
        m_Meta.PushConstants.push_back(pushConstants);
        m_Meta.Sets.push_back(set0);

        const std::unordered_map<std::string, std::vector<uint8_t>> stages = {{"vs", {1, 2, 3, 4}},
                                                                             {"fs", {5, 6, 7, 8}}};
        std::string error;
        std::error_code directoryError;
        std::filesystem::create_directories(ReflectionPackageDirectory(), directoryError);
        ASSERT_FALSE(directoryError) << directoryError.message();
        ASSERT_TRUE(SaveShaderPkg(ReflectionPackageDirectory() / kReflectionPackage, m_Meta, stages, std::nullopt,
                                  &error))
            << error;
        s_ReflectionPackageLookups = 0;
    }

    void TearDown() override
    {
        Rendering::Utils::SetShaderPathResolver(m_PreviousResolver);
        std::error_code ec;
        std::filesystem::remove_all(ReflectionPackageDirectory(), ec);
    }

    // Loads into `asset` a pipeline whose `passCount` fullscreen passes all name kReflectionPackage,
    // each with one push constant and one input the package does not declare.
    static void LoadPipelineNamingThePackage(RenderPipelineAsset& asset, int passCount)
    {
        nlohmann::json passes = nlohmann::json::array();
        for (int i = 0; i < passCount; ++i)
            passes.push_back({{"id", "FX" + std::to_string(i)},
                              {"type", "FullscreenShader"},
                              {"shaderPkg", kReflectionPackage},
                              {"output", "View.Resolve"},
                              {"pushConstants", {{"goodKey", 1.0}, {"badKey", 2.0}}},
                              {"inputs", {{"uGood", "View.Color"}, {"uBad", "View.Color"}}}});
        const std::string text = nlohmann::json{{"schemaVersion", 2}, {"passes", passes}}.dump();
        ASSERT_TRUE(asset.LoadFromData(Vector<uint8>(text.begin(), text.end())));
    }

    static int LookupsOfOneDiskRead()
    {
        Rendering::ShaderPackage package;
        std::string error;
        EXPECT_TRUE(Rendering::LoadShaderPkg(kReflectionPackage, Rendering::ShaderSourceKind::SpirV, package, &error))
            << error;
        const int lookups = s_ReflectionPackageLookups;
        s_ReflectionPackageLookups = 0;
        return lookups;
    }

    Rendering::ShaderMeta m_Meta;
    Rendering::Utils::ShaderPathResolverFunc m_PreviousResolver = nullptr;
};
} // namespace

TEST_F(ShaderPackageReflectionTest, ACompileReadsAPackageOnceHoweverManyPassesNameIt)
{
    const int lookupsPerRead = LookupsOfOneDiskRead();
    ASSERT_GT(lookupsPerRead, 0);

    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    LoadPipelineNamingThePackage(asset, 3);
    const auto bp = RenderPipelineCompiler{}.Compile(asset, BuildRegistry());
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_EQ(s_ReflectionPackageLookups, lookupsPerRead);
    for (const char* pass : {"FX0", "FX1", "FX2"})
    {
        int badKeyWarnings = 0;
        for (const auto& issue : bp.issues)
            badKeyWarnings += issue.nodeId == pass && issue.message.find("badKey") != std::string::npos;
        EXPECT_EQ(badKeyWarnings, 1) << pass << IssuesToString(bp);
    }
}

TEST_F(ShaderPackageReflectionTest, AServedReflectionIsNotReadFromDiskAndGivesTheSameWarnings)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    LoadPipelineNamingThePackage(asset, 2);
    const auto fromDisk = RenderPipelineCompiler{}.Compile(asset, BuildRegistry());
    s_ReflectionPackageLookups = 0;

    int lookupCalls = 0;
    const ShaderMetaLookup servePackage = [this, &lookupCalls](const std::string& package, Rendering::ShaderMeta& out)
    {
        ++lookupCalls;
        if (package != kReflectionPackage)
            return false;
        out = m_Meta;
        return true;
    };
    const auto served = RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                                         UnknownPassTypes::Refused, servePackage);
    EXPECT_EQ(s_ReflectionPackageLookups, 0);
    EXPECT_EQ(lookupCalls, 1);
    EXPECT_FALSE(served.HasErrors()) << IssuesToString(served);
    EXPECT_TRUE(HasIssue(served, PipelineIssueSeverity::Warning, "badKey")) << IssuesToString(served);
    EXPECT_TRUE(HasIssue(served, PipelineIssueSeverity::Warning, "uBad")) << IssuesToString(served);
    EXPECT_EQ(IssuesToString(served), IssuesToString(fromDisk));
}

TEST_F(ShaderPackageReflectionTest, APreloadedPackageServesTheCompileAndStaysForItsNode)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    LoadPipelineNamingThePackage(asset, 2);
    FrameOrchestrator spine;
    spine.PreLoadRenderPipelineShaderPackages(asset, Rendering::ShaderSourceKind::SpirV);
    const int preloadLookups = s_ReflectionPackageLookups;
    s_ReflectionPackageLookups = 0;
    ASSERT_EQ(preloadLookups, LookupsOfOneDiskRead());

    const auto bp = RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                                     UnknownPassTypes::Refused,
                                                     FrameOrchestratorTestAccess::PreLoadedShaderMeta(spine));
    EXPECT_EQ(s_ReflectionPackageLookups, 0);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "badKey")) << IssuesToString(bp);

    Rendering::ShaderPackage package;
    ASSERT_TRUE(spine.TryConsumePreLoadedShaderPackage(kReflectionPackage, package));
    EXPECT_EQ(package.stageBytes.at("fs"), (std::vector<uint8_t>{5, 6, 7, 8}));
    EXPECT_FALSE(spine.TryConsumePreLoadedShaderPackage(kReflectionPackage, package));
}

TEST_F(ShaderPackageReflectionTest, ALookupThatMissesOnePackageReadsItFromDiskAndServesOnlyTheOther)
{
    const int lookupsPerRead = LookupsOfOneDiskRead();
    // The other package is not on the disk: only the lookup knows it, with its own reflection.
    constexpr const char* kOtherPackage = "ge_reflection_store_other.shaderpkg";
    Rendering::ShaderMeta otherMeta = m_Meta;
    otherMeta.PushConstants[0].Block.Members[0].Name = "otherKey";
    otherMeta.Sets[0].Bindings[0].Name = "uOther";

    const nlohmann::json passes = nlohmann::json::array(
        {{{"id", "FX"},
          {"type", "FullscreenShader"},
          {"shaderPkg", kReflectionPackage},
          {"output", "View.Resolve"},
          {"pushConstants", {{"goodKey", 1.0}}},
          {"inputs", {{"uGood", "View.Color"}}}},
         {{"id", "Other"},
          {"type", "FullscreenShader"},
          {"shaderPkg", kOtherPackage},
          {"output", "View.Resolve"},
          {"pushConstants", {{"otherKey", 1.0}}},
          {"inputs", {{"uOther", "View.Color"}}}}});
    const std::string text = nlohmann::json{{"schemaVersion", 2}, {"passes", passes}}.dump();
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    ASSERT_TRUE(asset.LoadFromData(Vector<uint8>(text.begin(), text.end())));

    std::vector<std::string> asked;
    const ShaderMetaLookup serveOther = [&asked, &otherMeta](const std::string& package, Rendering::ShaderMeta& out)
    {
        asked.push_back(package);
        if (package != kOtherPackage)
            return false;
        out = otherMeta;
        return true;
    };
    const auto bp = RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                                     UnknownPassTypes::Refused, serveOther);
    EXPECT_FALSE(bp.HasErrors()) << IssuesToString(bp);
    EXPECT_EQ(s_ReflectionPackageLookups, lookupsPerRead);
    EXPECT_EQ(asked, (std::vector<std::string>{kReflectionPackage, kOtherPackage}));
    for (const char* name : {"goodKey", "uGood", "otherKey", "uOther"})
        EXPECT_EQ(IssuesToString(bp).find(name), std::string::npos) << name << IssuesToString(bp);
}

TEST_F(ShaderPackageReflectionTest, AClosedStoreServesNothingAndTheCompileReadsTheDisk)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    LoadPipelineNamingThePackage(asset, 2);
    FrameOrchestrator spine;
    spine.PreLoadRenderPipelineShaderPackages(asset, Rendering::ShaderSourceKind::SpirV);
    s_ReflectionPackageLookups = 0;
    const int lookupsPerRead = LookupsOfOneDiskRead();

    FrameOrchestratorTestAccess::ClosePreLoadedShaderPackages(spine);
    EXPECT_TRUE(FrameOrchestratorTestAccess::PreLoadedShaderPackagesClosed(spine));
    const auto bp = RenderPipelineCompiler{}.Compile(asset, BuildRegistry(), Rendering::ShaderSourceKind::SpirV,
                                                     UnknownPassTypes::Refused,
                                                     FrameOrchestratorTestAccess::PreLoadedShaderMeta(spine));
    EXPECT_EQ(s_ReflectionPackageLookups, lookupsPerRead);
    EXPECT_TRUE(HasIssue(bp, PipelineIssueSeverity::Warning, "badKey")) << IssuesToString(bp);

    Rendering::ShaderPackage package;
    EXPECT_FALSE(spine.TryConsumePreLoadedShaderPackage(kReflectionPackage, package));
    spine.PreLoadRenderPipelineShaderPackages(asset, Rendering::ShaderSourceKind::SpirV);
    EXPECT_FALSE(spine.TryConsumePreLoadedShaderPackage(kReflectionPackage, package));
}

TEST_F(ShaderPackageReflectionTest, TheStoreServesTheReflectionOfOnlyThePackagesItHolds)
{
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("reflection.rendergraph"));
    LoadPipelineNamingThePackage(asset, 1);
    FrameOrchestrator spine;
    spine.PreLoadRenderPipelineShaderPackages(asset, Rendering::ShaderSourceKind::SpirV);
    const ShaderMetaLookup lookup = FrameOrchestratorTestAccess::PreLoadedShaderMeta(spine);
    Rendering::ShaderMeta meta;
    EXPECT_TRUE(lookup(kReflectionPackage, meta));
    EXPECT_FALSE(lookup("ge_reflection_store_missing.shaderpkg", meta));
}

TEST(RenderPipelineCompiler, ShaderPackagesOfListsEachPackageOnceAfterTheSourceOverrides)
{
    const std::string text = R"json({
      "schemaVersion": 2,
      "passes": [
        { "id": "A", "type": "FullscreenShader", "shaderPkg": "a.shaderpkg" },
        { "id": "B", "type": "FullscreenShader", "shaderPkg": "b.shaderpkg",
          "shaderSourceOverrides": { "spirv": { "shaderPkg": "b_native.shaderpkg" } } },
        { "id": "C", "type": "ComputeShader", "shaderPkg": "a.shaderpkg" },
        { "id": "D", "type": "ComputeShader", "shaderPkg": "d.shaderpkg",
          "shaderSourceOverrides": { "spirv": null } },
        { "id": "World", "type": "WorldRender" }
      ]
    })json";
    RenderPipelineAsset asset(GUID::Null(), std::filesystem::path("packages.rendergraph"));
    asset.LoadFromData(Vector<uint8>(text.begin(), text.end()));

    EXPECT_EQ(RenderPipelineCompiler::ShaderPackagesOf(asset, Rendering::ShaderSourceKind::SpirV),
              (std::vector<std::string>{"a.shaderpkg", "b_native.shaderpkg"}));
    EXPECT_EQ(RenderPipelineCompiler::ShaderPackagesOf(asset, Rendering::ShaderSourceKind::Wgsl),
              (std::vector<std::string>{"a.shaderpkg", "b.shaderpkg", "d.shaderpkg"}));
}

