// The shader inspector's stage handling for a Slang module. A .slang file carries
// no stage in its extension: the inspector takes the stage from main's
// [shader("...")] attribute (the Slang lane compiles only main), offers the stage
// picker, and names the entry point. A module with no staged main gets no stage and
// no compile, and with the Slang lane off no module is compiled. A shader that does not compile
// shows the compiler's text, which names the defines it compiled with.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/ShaderInspector.h"

#include "Assets/AssetRegistry.h"
#include "Assets/ShaderSourceAsset.h"
#include "Core/Engine.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/UIElement.h"

#include "SharedEditorEngineTest.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

struct InspectorTexts
{
    std::vector<std::string> Labels;
    std::vector<std::string> Buttons;
    std::vector<std::string> TextAreas;
};

void CollectTexts(const UIElement& element, InspectorTexts& out)
{
    if (const auto* label = dynamic_cast<const Label*>(&element))
        out.Labels.push_back(label->GetText());
    if (const auto* button = dynamic_cast<const Button*>(&element))
        out.Buttons.push_back(button->GetText());
    if (const auto* textArea = dynamic_cast<const TextArea*>(&element))
        out.TextAreas.push_back(textArea->GetValue());
    for (const auto& child : element.GetChildren())
        CollectTexts(*child, out);
}

bool Contains(const std::vector<std::string>& texts, const std::string& text)
{
    return std::find(texts.begin(), texts.end(), text) != texts.end();
}

bool AnyStartsWith(const std::vector<std::string>& texts, const std::string& prefix)
{
    return std::any_of(texts.begin(), texts.end(), [&prefix](const std::string& t) { return t.starts_with(prefix); });
}

void WriteSource(const std::filesystem::path& path, const std::string& source)
{
    std::ofstream out(path, std::ios::binary);
    out << source;
}

// The texts of the registered shader inspector built for the shader source file at `path`.
InspectorTexts InspectShaderFile(const std::filesystem::path& path)
{
    RegisterShaderInspector();
    InspectorFn* fn = InspectorRegistry::Get().TryGetAssetInspector(AssetType::Shader);
    EXPECT_NE(fn, nullptr);
    if (!fn)
        return {};

    ShaderSourceAsset asset(GUID::Generate(), path);
    UIElement root("div");
    InspectorContext context{};
    context.Parent = &root;
    context.Object = &asset;
    (*fn)(context);

    InspectorTexts texts;
    CollectTexts(root, texts);
    return texts;
}

// The texts of the shader inspector for `source`, written as `fileName` in a temporary folder under no source root.
InspectorTexts InspectShaderSource(const std::string& fileName, const std::string& source)
{
    const TestUtils::ScopedTempDir tmpDir{TestUtils::MakeUniqueTempDirectory("ge_shader_inspector")};
    const std::filesystem::path path = tmpDir.Path() / fileName;
    WriteSource(path, source);
    return InspectShaderFile(path);
}

} // namespace

// The inspector reads the engine's asset manager, so the tests run on the process's shared editor engine.
class ShaderInspectorSlang : public EditorTesting::SharedEditorEngineTest
{
};

// The compile tests also mount a temporary source with a store of its own, so a test can set a source's
// `shader_defines` in the asset database.
class ShaderInspectorCompile : public EditorTesting::SharedEditorEngineTest
{
  protected:
    static void SetUpTestSuite()
    {
        SharedEditorEngineTest::SetUpTestSuite();
        s_Root = TestUtils::MakeUniqueTempDirectory("ge_shader_inspector_compile");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = std::string(kSourceAlias);
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource(kSourceAlias);
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    static constexpr std::string_view kSourceAlias = "shaderinspectorcompile";
    static inline std::filesystem::path s_Root;
};

TEST_F(ShaderInspectorSlang, AComputeModuleShowsTheComputeStageThePickerAndTheEntryPoint)
{
    const InspectorTexts texts = InspectShaderSource("hzb_like.slang",
                                                     "[shader(\"compute\")]\n"
                                                     "[numthreads(8, 8, 1)]\n"
                                                     "void main(uint3 tid : SV_DispatchThreadID) {}\n");

    EXPECT_TRUE(Contains(texts.Labels, "Stage: Compute (cs)")) << "the stage comes from the [shader] attribute";
    EXPECT_TRUE(Contains(texts.Labels, "Entry point: main"));
    for (const char* stage : {"Vertex", "Fragment", "Compute", "Geometry"})
        EXPECT_TRUE(Contains(texts.Buttons, stage)) << "the stage picker lacks " << stage;
}

TEST_F(ShaderInspectorSlang, AModuleWithNoEntryPointHasNoStageAndIsNotCompiled)
{
    const InspectorTexts texts = InspectShaderSource("types_only.slang",
                                                     "module types_only;\n"
                                                     "public struct Params { float4 Value; }\n");

    EXPECT_TRUE(AnyStartsWith(texts.Labels, "Stage: none.")) << "a module without an entry point has no stage";
    EXPECT_TRUE(texts.TextAreas.empty()) << "a module without an entry point is not compiled, so it shows no failure";
}

TEST_F(ShaderInspectorSlang, TheStageComesFromMainsAttributeNotTheFirstAttribute)
{
    const InspectorTexts texts = InspectShaderSource("two_entries.slang",
                                                     "[shader(\"vertex\")]\n"
                                                     "float4 helperVertex() : SV_Position { return float4(0, 0, 0, 1); }\n"
                                                     "[shader(\"compute\")]\n"
                                                     "[numthreads(8, 8, 1)]\n"
                                                     "void main(uint3 tid : SV_DispatchThreadID) {}\n");

    EXPECT_TRUE(Contains(texts.Labels, "Stage: Compute (cs)")) << "the Slang lane compiles main, so main's stage is shown";
}

TEST_F(ShaderInspectorSlang, AStageThePickerCannotShowIsNamed)
{
    const InspectorTexts texts = InspectShaderSource("hull_main.slang",
                                                     "[shader(\"hull\")]\n"
                                                     "void main() {}\n");

    EXPECT_TRUE(Contains(texts.Labels, "Stage: none. main is a hull entry point, a stage the inspector does not compile."));
    EXPECT_TRUE(texts.TextAreas.empty());
}

TEST_F(ShaderInspectorSlang, WithTheSlangLaneOffAModuleIsNotCompiledAndTheLineSaysHowToTurnItOn)
{
    const char* prior = std::getenv("GE_SHADER_SLANG_LANE");
    const std::string saved = prior ? prior : "";
    Testing::SetEnvVar("GE_SHADER_SLANG_LANE", "");

    const InspectorTexts texts = InspectShaderSource("lane_off.slang",
                                                     "[shader(\"compute\")]\n"
                                                     "[numthreads(8, 8, 1)]\n"
                                                     "void main(uint3 tid : SV_DispatchThreadID) {}\n");
    Testing::SetEnvVar("GE_SHADER_SLANG_LANE", saved.c_str());

    EXPECT_TRUE(AnyStartsWith(texts.Labels, "Not compiled: the Slang lane is off. Start the editor with GE_SHADER_SLANG_LANE=1"));
    EXPECT_TRUE(texts.TextAreas.empty()) << "a lane that is off is not a compile failure";
}

TEST_F(ShaderInspectorSlang, AFunctionWhoseNameEndsInMainIsNotTakenForMain)
{
    const InspectorTexts texts = InspectShaderSource("domain_first.slang",
                                                     "[shader(\"vertex\")]\n"
                                                     "float4 domain() : SV_Position { return float4(0, 0, 0, 1); }\n"
                                                     "[shader(\"compute\")]\n"
                                                     "[numthreads(8, 8, 1)]\n"
                                                     "void main(uint3 tid : SV_DispatchThreadID) {}\n");

    EXPECT_TRUE(Contains(texts.Labels, "Stage: Compute (cs)")) << "domain() is not main";
}

TEST_F(ShaderInspectorCompile, AShaderThatDoesNotCompileShowsTheCompilerTextWithNoWhiteSpaceAtItsEnd)
{
    const InspectorTexts texts = InspectShaderSource("broken.vert",
                                                     "#version 450\n"
                                                     "void main() { this is not glsl; }\n");

    ASSERT_EQ(texts.TextAreas.size(), 1u);
    const std::string& shown = texts.TextAreas.front();
    EXPECT_TRUE(shown.starts_with("Compile/reflect failed:\nCompile failed (vs):\n")) << shown;
    EXPECT_EQ(shown.find_last_not_of(" \t\n\v\f\r"), shown.size() - 1) << shown;
}

// The defines of a source split at ',', ';' and line breaks; each is trimmed, and an empty one is dropped.
TEST_F(ShaderInspectorCompile, TheDefinesAreSplitTrimmedAndTheEmptyOnesDropped)
{
    const std::filesystem::path path = s_Root / "defines.vert";
    WriteSource(path, "#version 450\nvoid main() { this is not glsl; }\n");
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().SetMetaValue(
        path, "shader_defines", ", A , ;\n\t , B\nC"));

    const InspectorTexts texts = InspectShaderFile(path);

    ASSERT_EQ(texts.TextAreas.size(), 1u);
    EXPECT_NE(texts.TextAreas.front().find("\nDefines: A, B, C\n"), std::string::npos) << texts.TextAreas.front();
}
