// Every row label of a hand-built inspector reads as words: no field name ("MeshId", "NearZ")
// and no key of a file ("kind", "size.bytes"). Each case builds one inspector and reads every label.
#include "InspectorRegistry.h"
#include "Inspectors/AtmosphericCloudLayerInspector.h"
#include "Inspectors/AudioEmitterInspector.h"
#include "Inspectors/MeshRendererInspector.h"
#include "Inspectors/PostProcessEffects/ColorFilterEffectInspector.h"
#include "Inspectors/PostProcessEffects/CrtEffectInspector.h"
#include "Inspectors/PostProcessVolumeInspector.h"
#include "Inspectors/RenderPipelineInspector.h"
#include "Inspectors/VolumetricCloudsInspector.h"

#include "Assets/RenderPipelineAsset.h"
#include "Components/Audio/AudioEmitter.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/PostProcessEffects/AtmosphericCloudLayer.h"
#include "Components/Rendering/PostProcessEffects/ColorFilterEffect.h"
#include "Components/Rendering/PostProcessEffects/CrtEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
struct LabelCase
{
    const char* Name;
    void (*Register)();
    ECS::EntityHandle (*Create)(ECS::World&);
    // The inspected component: the entity can also hold the components that it requires.
    ECS::ComponentTypeId (*Inspected)();
};

template<typename TComponent>
ECS::EntityHandle CreateDefault(ECS::World& world)
{
    return world.Create(TComponent{}).GetHandle();
}

template<typename TComponent>
ECS::ComponentTypeId TypeIdOf()
{
    return ECS::GetComponentTypeId<TComponent>();
}

bool IsLower(char c)
{
    return c >= 'a' && c <= 'z';
}

bool IsUpper(char c)
{
    return c >= 'A' && c <= 'Z';
}

// Returns why a label reads as a name in code instead of words, or an empty string when it reads as words.
std::string IdentifierShape(const std::string& text)
{
    for (size_t i = 1; i < text.size(); ++i)
        if (IsLower(text[i - 1]) && IsUpper(text[i]))
            return "an inner capital with no space before it";
    if (text.find_first_of("._[]") != std::string::npos)
        return "a key path";
    if (IsLower(text.front()))
        return "a lowercase key";
    return {};
}

void CollectRowLabels(const UIElement& element, std::vector<std::string>& labels)
{
    if (const auto* label = dynamic_cast<const Label*>(&element); label && label->HasClass("inspector-label"))
        labels.push_back(label->GetText());
    for (const auto& child : element.GetChildren())
        CollectRowLabels(*child, labels);
}

void ExpectEveryLabelReadsAsWords(const UIElement& root)
{
    std::vector<std::string> labels;
    CollectRowLabels(root, labels);
    ASSERT_FALSE(labels.empty()) << "the inspector built no row label";
    for (const std::string& label : labels)
    {
        if (label.empty())
            continue;
        const std::string shape = IdentifierShape(label);
        EXPECT_TRUE(shape.empty()) << "row label \"" << label << "\" is " << shape;
    }
}

// A heading or a readout that names a key of the pipeline file in its tooltip. Its name is the text
// before the first colon ("Schema Version: 2" names "Schema Version").
void CollectKeyHeadingNames(const UIElement& element, std::vector<std::string>& names)
{
    if (const auto* label = dynamic_cast<const Label*>(&element);
        label && !label->HasClass("inspector-label") && !label->GetTooltip().empty())
    {
        const std::string& text = label->GetText();
        names.push_back(text.substr(0, text.find(':')));
    }
    for (const auto& child : element.GetChildren())
        CollectKeyHeadingNames(*child, names);
}

void ExpectEveryKeyHeadingReadsAsWords(const UIElement& root)
{
    std::vector<std::string> names;
    CollectKeyHeadingNames(root, names);
    ASSERT_FALSE(names.empty()) << "the inspector built no heading with a file key tooltip";
    for (const std::string& name : names)
    {
        if (name.empty())
            continue;
        const std::string shape = IdentifierShape(name);
        EXPECT_TRUE(shape.empty()) << "heading \"" << name << "\" is " << shape;
    }
}

// The inspectors read the engine's asset manager, so the engine starts once per process.
void InitializeEngine()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (engine.IsInitialized())
        return;
    ScriptsConfig scripts{};
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAsyncHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    engine.SetScriptsConfig(scripts);
    ApplicationConfig config{};
    config.AssetDirectory = ".";
    config.WorkspaceDirectory = ".";
    config.EnableEditor = true;
    ASSERT_TRUE(engine.Initialize(config));
}

class InspectorRowLabelWordsTests : public ::testing::TestWithParam<LabelCase>
{
protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    ECS::World World;
    Editor::UndoRedoService Undo;
    UIElement Root;
};

TEST_P(InspectorRowLabelWordsTests, EveryRowLabelReadsAsWords)
{
    GetParam().Register();
    const ECS::EntityHandle entity = GetParam().Create(World);
    InspectorContext context{};
    context.Parent = &Root;
    context.World = &World;
    context.Entity = entity;
    context.Undo = &Undo;
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector(GetParam().Inspected());
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);
    ExpectEveryLabelReadsAsWords(Root);
}

INSTANTIATE_TEST_SUITE_P(HandBuiltInspectors, InspectorRowLabelWordsTests, ::testing::Values(
    LabelCase{"MeshRenderer", RegisterMeshRendererInspector, CreateDefault<Components::MeshRenderer>,
              TypeIdOf<Components::MeshRenderer>},
    LabelCase{"ColorFilter", RegisterColorFilterEffectInspector, CreateDefault<Components::ColorFilterEffect>,
              TypeIdOf<Components::ColorFilterEffect>},
    LabelCase{"AtmosphericCloudLayer", RegisterAtmosphericCloudLayerInspector,
              CreateDefault<Components::AtmosphericCloudLayer>, TypeIdOf<Components::AtmosphericCloudLayer>},
    LabelCase{"AudioEmitter", RegisterAudioEmitterInspector, CreateDefault<Components::AudioEmitter>,
              TypeIdOf<Components::AudioEmitter>},
    LabelCase{"Crt", RegisterCrtEffectInspector, CreateDefault<Components::CrtEffect>, TypeIdOf<Components::CrtEffect>},
    LabelCase{"PostProcessVolume", RegisterPostProcessVolumeInspector, CreateDefault<Components::PostProcessVolume>,
              TypeIdOf<Components::PostProcessVolume>},
    LabelCase{"VolumetricClouds", RegisterVolumetricCloudsInspector, CreateDefault<Components::VolumetricClouds>,
              TypeIdOf<Components::VolumetricClouds>}),
    [](const ::testing::TestParamInfo<LabelCase>& parameter) { return parameter.param.Name; });

// One resource of each kind, one texture in each extent mode, and one pass of each shader type with
// every key the inspector edits, so that every row, heading and readout shows. Names that the file
// chooses are words, so that the test reads only the inspector's own text.
constexpr const char* kPipelineJson = R"JSON(
{
  "schemaVersion": 2,
  "pipelineName": "LabelPipe",
  "resources": {
    "Params": {
      "kind": "Buffer",
      "scope": "PerView",
      "memoryUsage": "Upload",
      "usage": ["ConstantBuffer"],
      "size": { "bytes": 16, "expression": "tiles * 4", "variables": { "tiles": 24 } }
    },
    "HalfColor": {
      "kind": "Texture",
      "scope": "PerView",
      "format": "RGBA8_UNORM",
      "usage": ["RenderTarget", "ShaderResource"],
      "extent": { "scale": [0.5, 0.5] }
    },
    "FixedColor": {
      "kind": "Texture",
      "scope": "Frame",
      "format": "RGBA8_UNORM",
      "usage": ["RenderTarget", "ShaderResource"],
      "extent": { "width": 64, "height": 64 }
    }
  },
  "passes": [
    {
      "id": "Overlay",
      "type": "FullscreenShader",
      "enabled": true,
      "shaderPkg": "Missing.shaderpkg",
      "alphaBlend": true,
      "output": "View.Resolve",
      "pushConstants": { "Strength": 0.5 }
    },
    {
      "id": "Tiles",
      "type": "ComputeShader",
      "enabled": true,
      "shaderPkg": "",
      "targetBuffer": "Params",
      "targetTexture": "HalfColor",
      "dispatch": { "x": 8, "y": "tiles", "z": 1 },
      "uniformWrites": { "Mode": { "u32x4": [1, 0, 0, 0] } }
    }
  ],
  "outputs": { "FinalColor": "View.Resolve" }
}
)JSON";

TEST(RenderPipelineInspectorRowLabels, EveryRowLabelAndHeadingReadsAsWords)
{
    InitializeEngine();
    RegisterRenderPipelineInspector();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::RenderPipeline);
    ASSERT_NE(inspector, nullptr);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("ge_label_words")};
    const std::filesystem::path path = directory.Path() / "LabelPipe.rendergraph";
    {
        std::ofstream out(path, std::ios::binary);
        ASSERT_TRUE(out.is_open()) << path.string();
        out << kPipelineJson;
    }
    RenderPipelineAsset pipeline(GUID::Generate(), path);
    ASSERT_TRUE(pipeline.Load());
    ASSERT_TRUE(pipeline.GetErrors().empty());

    UIElement root("div");
    InspectorContext context{};
    context.Parent = &root;
    context.Object = &pipeline;
    (*inspector)(context);
    ExpectEveryLabelReadsAsWords(root);
    ExpectEveryKeyHeadingReadsAsWords(root);
}
} // namespace
