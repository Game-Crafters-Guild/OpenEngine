// Declared int properties with range= in the Material Inspector stay inside [RangeMin, RangeMax]
// across label drags, slider drags, typed entries, resets, and undo/redo, while unbounded declared
// int properties remain unconstrained.

#include "Assets/MaterialAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "Input/KeyCodes.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/MaterialInspector.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "ScopedRenderingLoop.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UIMouseEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{

constexpr const char* kRangedIntSurfaceShader = R"(// @property int steps "Steps" default=4 range=1,8
// @property int unbounded "Unbounded" default=2
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    return o;
}
)";

constexpr const char* kRangedIntMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "RangedInt",
  "lightingModel": "StandardPBR",
  "surfaceShader": "ranged_int.glsl",
  "properties": {
    "steps": 4,
    "unbounded": 2
  },
  "textures": {}
}
)";

constexpr const char* kEdgeRangesSurfaceShader = R"(// @property int bias "Bias" default=0 range=-8,8
// @property int shifted "Shifted" range=3,6
// @property int midRange "Mid Range" default=10 range=5,20
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    return o;
}
)";

constexpr const char* kEdgeRangesMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "EdgeRangesInt",
  "lightingModel": "StandardPBR",
  "surfaceShader": "edge_ranges_int.glsl",
  "properties": {
    "bias": 0,
    "shifted": 99,
    "midRange": 10
  },
  "textures": {}
}
)";

constexpr const char* kFractionalAndLargeSurfaceShader = R"(// @property int fractional "Fractional" default=4 range=1.2,7.8
// @property int pinned "Pinned" default=2 range=1.9,2.1
// @property int between "Between" default=0 range=0.2,0.8
// @property int huge "Huge" default=100 range=-3000000000,3000000000
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    return o;
}
)";

constexpr const char* kFractionalAndLargeMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "FractionalAndLargeInt",
  "lightingModel": "StandardPBR",
  "surfaceShader": "fractional_large_int.glsl",
  "properties": {
    "fractional": 4,
    "pinned": 2,
    "between": 0,
    "huge": 100
  },
  "textures": {}
}
)";

constexpr float kFarDragLeftPx = -2400.0f;
constexpr float kFarDragRightPx = 2400.0f;

int32_t ReadInt32Lane(const Engine::Renderer::Material& material, uint32_t byteOffset)
{
    int32_t value = 0;
    std::memcpy(&value, material.GetCacheData() + byteOffset, sizeof(value));
    return value;
}

std::string EditorText(const IntField& field)
{
    for (const auto& child : field.GetChildren())
    {
        if (const auto* editor = dynamic_cast<const TextInput*>(child.get()))
            return editor->GetValue();
    }
    return {};
}

void TypeAndCommit(IntField& field, std::string_view text)
{
    field.OnFocusChanged(true);
    field.SelectAll();
    for (const char ch : text)
        field.OnChar(static_cast<unsigned char>(ch));
    field.OnKey(Input::kKeyCode_Enter, 0, nullptr);
    field.OnFocusChanged(false);
}

int32_t ReadSavedIntProperty(const std::filesystem::path& materialPath, const std::string& key)
{
    std::ifstream input(materialPath, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const nlohmann::json parsed = nlohmann::json::parse(text);
    return parsed.at("properties").at(key).get<int32_t>();
}

int32_t ReadDocumentIntProperty(const MaterialAsset& material, const std::string& key)
{
    return std::get<int32_t>(material.GetDocument().properties.at(key));
}

class MaterialInspectorIntRangeTests : public GameEngine::EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_RenderServices.Initialize(m_Device));
        m_RenderingLoop.emplace(m_RenderServices);
        ASSERT_TRUE(m_RenderingLoop->IsEnabled());

        const std::filesystem::path shaders = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaders)) << shaders.string();
        Rendering::MaterialBuildContext context{};
        context.AdapterShaderDir = shaders;
        context.CacheRoot = m_TempDir.Path() / "ShaderCache";
        context.IncludeDirs = {shaders};
        m_RenderServices.Materials().SetMaterialBuildContext(context);
    }

    void TearDown() override
    {
        InspectorDrag::ClearLabelDragState();
        m_Root.RemoveAllChildren();
        m_History.Clear();
        m_Material.reset();
        m_RenderingLoop.reset();
        if (m_Device)
            m_RenderServices.Shutdown();
    }

    Engine::Renderer::Material* LoadAndInspect(std::string_view shaderFileName, std::string_view shaderSource,
                                               std::string_view materialFileName, std::string_view materialJson)
    {
        if (!FileSystem::ReplaceFileContents(m_TempDir.Path() / std::string(shaderFileName), shaderSource))
            return nullptr;
        m_MaterialPath = m_TempDir.Path() / std::string(materialFileName);
        if (!FileSystem::ReplaceFileContents(m_MaterialPath, materialJson))
            return nullptr;

        m_Material = std::make_unique<MaterialAsset>(GUID::Generate(), m_MaterialPath);
        if (!m_Material->Load())
            return nullptr;

        auto* runtimeMaterial =
            m_RenderServices.Materials().Registry().Register(m_Material->GetGUID(), m_Material->GetDocument());
        if (!runtimeMaterial)
            return nullptr;
        Engine::Renderer::Material::TestFactory::SetMaterialAssetPath(*runtimeMaterial, m_Material->GetPath());
        const auto declared =
            m_RenderServices.Materials().ResolveDeclaredProperties(m_Material->GetDocument(), m_Material->GetPath());
        m_RenderServices.Materials().Registry().ApplyPropertyTable(*runtimeMaterial, declared);

        RebuildInspector();
        return runtimeMaterial;
    }

    void RebuildInspector()
    {
        InspectorDrag::ClearLabelDragState();
        m_Root.RemoveAllChildren();
        BuildMaterialInspectorUI(&m_Root, m_Material.get(), {}, {}, &m_History);
    }

    Engine::Renderer::Material* FindRuntimeMaterial()
    {
        return m_Material ? m_RenderServices.Materials().Registry().Find(m_Material->GetGUID()) : nullptr;
    }

    TestUtils::ScopedTempDir m_TempDir{TestUtils::MakeUniqueTempDirectory("ge_material_inspector_int_range")};
    std::filesystem::path m_MaterialPath;
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_RenderServices;
    std::optional<GameEngine::EditorTesting::ScopedRenderingLoop> m_RenderingLoop;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
    UIElement m_Root;
};

TEST_F(MaterialInspectorIntRangeTests, RangedIntDragTypingAndResetStayWithinDeclaredBounds)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("ranged_int.glsl", kRangedIntSurfaceShader, "RangedInt.material", kRangedIntMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* stepsProperty = table->Find("steps");
    const Rendering::ShaderProperty* unboundedProperty = table->Find("unbounded");
    ASSERT_NE(stepsProperty, nullptr);
    ASSERT_NE(unboundedProperty, nullptr);
    ASSERT_TRUE(stepsProperty->HasRange);
    ASSERT_FALSE(unboundedProperty->HasRange);

    Label* stepsLabel = ::EditorTesting::FindLabel(m_Root, "Steps");
    UIElement* stepsRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(stepsLabel, nullptr);
    ASSERT_NE(stepsRow, nullptr);
    auto* stepsSlider = ::EditorTesting::FindFirst<Slider>(*stepsRow);
    auto* stepsField = ::EditorTesting::FindFirst<IntField>(*stepsRow);
    ASSERT_NE(stepsSlider, nullptr) << "ranged int property should show a slider";
    ASSERT_NE(stepsField, nullptr);
    EXPECT_FLOAT_EQ(stepsSlider->GetMin(), 1.0f);
    EXPECT_FLOAT_EQ(stepsSlider->GetMax(), 8.0f);
    EXPECT_FLOAT_EQ(stepsSlider->GetStep(), 1.0f);
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 4.0f);
    EXPECT_EQ(stepsField->GetValue(), 4);
    EXPECT_EQ(EditorText(*stepsField), "4");

    // Drag past lower bound (< 1): live preview and committed value stay at 1.
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseMove, kFarDragLeftPx);
    EXPECT_EQ(stepsField->GetValue(), 1);
    EXPECT_EQ(EditorText(*stepsField), "1");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 1.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 1);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseUp, kFarDragLeftPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 1);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 1);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 1);

    // Rebuild as the editor does after commit, verify the persisted lower bound, then drag past upper bound (> 8).
    RebuildInspector();
    stepsLabel = ::EditorTesting::FindLabel(m_Root, "Steps");
    stepsRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(stepsLabel, nullptr);
    ASSERT_NE(stepsRow, nullptr);
    stepsSlider = ::EditorTesting::FindFirst<Slider>(*stepsRow);
    stepsField = ::EditorTesting::FindFirst<IntField>(*stepsRow);
    ASSERT_NE(stepsSlider, nullptr);
    ASSERT_NE(stepsField, nullptr);
    EXPECT_EQ(stepsField->GetValue(), 1);
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 1.0f);

    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseMove, kFarDragRightPx);
    EXPECT_EQ(stepsField->GetValue(), 8);
    EXPECT_EQ(EditorText(*stepsField), "8");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 8.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseUp, kFarDragRightPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 8);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 8);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);

    // Direct slider edits past both ends also stay inside [1, 8] and keep the number box synced.
    stepsSlider->SetValue(-20.0f);
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 1.0f);
    EXPECT_EQ(stepsField->GetValue(), 1);
    EXPECT_EQ(EditorText(*stepsField), "1");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 1);

    stepsSlider->SetValue(50.0f);
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 8.0f);
    EXPECT_EQ(stepsField->GetValue(), 8);
    EXPECT_EQ(EditorText(*stepsField), "8");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 8);

    // Typed entries past both ends clamp into [1, 8] and update the displayed text.
    TypeAndCommit(*stepsField, "0");
    m_History.CommitPendingEdit();
    EXPECT_EQ(stepsField->GetValue(), 1);
    EXPECT_EQ(EditorText(*stepsField), "1");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 1.0f);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 1);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 1);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 1);

    TypeAndCommit(*stepsField, "-10");
    m_History.CommitPendingEdit();
    EXPECT_EQ(stepsField->GetValue(), 1);
    EXPECT_EQ(EditorText(*stepsField), "1");
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 1);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 1);

    TypeAndCommit(*stepsField, "50");
    m_History.CommitPendingEdit();
    EXPECT_EQ(stepsField->GetValue(), 8);
    EXPECT_EQ(EditorText(*stepsField), "8");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 8.0f);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 8);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 8);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);

    // Move to an interior value, rebuild the inspector, and double-click the label to reset to default=4.
    TypeAndCommit(*stepsField, "6");
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 6);

    RebuildInspector();
    stepsLabel = ::EditorTesting::FindLabel(m_Root, "Steps");
    stepsRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(stepsLabel, nullptr);
    ASSERT_NE(stepsRow, nullptr);
    stepsSlider = ::EditorTesting::FindFirst<Slider>(*stepsRow);
    stepsField = ::EditorTesting::FindFirst<IntField>(*stepsRow);
    ASSERT_NE(stepsSlider, nullptr);
    ASSERT_NE(stepsField, nullptr);
    EXPECT_EQ(stepsField->GetValue(), 6);

    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseUp, 0.0f);
    ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
    m_History.CommitPendingEdit();
    EXPECT_EQ(stepsField->GetValue(), 4);
    EXPECT_EQ(EditorText(*stepsField), "4");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 4.0f);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 4);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 4);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 4);

    // Undo and redo round-trip the reset cleanly.
    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 6);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 6);
    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 4);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 4);

    // Control: unbounded int property keeps no slider and accepts arbitrary negative and large values.
    UIElement* unboundedRow = ::EditorTesting::FindLabelRow(m_Root, "Unbounded");
    ASSERT_NE(unboundedRow, nullptr);
    EXPECT_EQ(::EditorTesting::FindFirst<Slider>(*unboundedRow), nullptr);
    auto* unboundedField = ::EditorTesting::FindFirst<IntField>(*unboundedRow);
    ASSERT_NE(unboundedField, nullptr);

    TypeAndCommit(*unboundedField, "-100");
    EXPECT_EQ(unboundedField->GetValue(), -100);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "unbounded"), -100);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "unbounded"), -100);

    TypeAndCommit(*unboundedField, "500");
    EXPECT_EQ(unboundedField->GetValue(), 500);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "unbounded"), 500);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "unbounded"), 500);
}

TEST_F(MaterialInspectorIntRangeTests, NegativeRangeOutOfRangeDefaultAndMultiDigitTypingWorkCleanly)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("edge_ranges_int.glsl", kEdgeRangesSurfaceShader, "EdgeRangesInt.material", kEdgeRangesMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* biasProperty = table->Find("bias");
    ASSERT_NE(biasProperty, nullptr);

    // Negative range [-8, 8].
    Label* biasLabel = ::EditorTesting::FindLabel(m_Root, "Bias");
    UIElement* biasRow = ::EditorTesting::FindLabelRow(m_Root, "Bias");
    ASSERT_NE(biasLabel, nullptr);
    ASSERT_NE(biasRow, nullptr);
    auto* biasField = ::EditorTesting::FindFirst<IntField>(*biasRow);
    ASSERT_NE(biasField, nullptr);

    ::EditorTesting::SendLabelMouse(*biasLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*biasLabel, kEventMouseMove, kFarDragLeftPx);
    ::EditorTesting::SendLabelMouse(*biasLabel, kEventMouseUp, kFarDragLeftPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(biasField->GetValue(), -8);
    EXPECT_EQ(EditorText(*biasField), "-8");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "bias"), -8);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), biasProperty->ByteOffset), -8);

    TypeAndCommit(*biasField, "50");
    m_History.CommitPendingEdit();
    EXPECT_EQ(biasField->GetValue(), 8);
    EXPECT_EQ(EditorText(*biasField), "8");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "bias"), 8);

    // Shifted range [3, 6] with out-of-range stored value (99) and omitted default (0):
    // initial display clamps to 6 and double-click reset clamps 0 into [3, 6] -> 3.
    Label* shiftedLabel = ::EditorTesting::FindLabel(m_Root, "Shifted");
    UIElement* shiftedRow = ::EditorTesting::FindLabelRow(m_Root, "Shifted");
    ASSERT_NE(shiftedLabel, nullptr);
    ASSERT_NE(shiftedRow, nullptr);
    auto* shiftedField = ::EditorTesting::FindFirst<IntField>(*shiftedRow);
    ASSERT_NE(shiftedField, nullptr);
    EXPECT_EQ(shiftedField->GetValue(), 6);
    EXPECT_EQ(EditorText(*shiftedField), "6");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "shifted"), 99);

    ::EditorTesting::SendLabelMouse(*shiftedLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*shiftedLabel, kEventMouseUp, 0.0f);
    ::EditorTesting::SendLabelMouse(*shiftedLabel, kEventMouseDown, 0.0f);
    m_History.CommitPendingEdit();
    EXPECT_EQ(shiftedField->GetValue(), 3);
    EXPECT_EQ(EditorText(*shiftedField), "3");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "shifted"), 3);

    // Multi-digit typing where the first digit is below min ("1" on the way to "12" in [5, 20]):
    // typing "1" must not overwrite the editor text before "2" arrives.
    UIElement* midRow = ::EditorTesting::FindLabelRow(m_Root, "Mid Range");
    ASSERT_NE(midRow, nullptr);
    auto* midField = ::EditorTesting::FindFirst<IntField>(*midRow);
    ASSERT_NE(midField, nullptr);
    TypeAndCommit(*midField, "12");
    m_History.CommitPendingEdit();
    EXPECT_EQ(midField->GetValue(), 12);
    EXPECT_EQ(EditorText(*midField), "12");
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "midRange"), 12);
}

TEST_F(MaterialInspectorIntRangeTests, FractionalSingleValueAndLargeIntRangesClampWithoutOverflow)
{
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect(
        "fractional_large_int.glsl", kFractionalAndLargeSurfaceShader, "FractionalAndLargeInt.material",
        kFractionalAndLargeMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);

    // Fractional bounds [1.2, 7.8] -> inclusive integer bounds [2, 7].
    UIElement* fractionalRow = ::EditorTesting::FindLabelRow(m_Root, "Fractional");
    ASSERT_NE(fractionalRow, nullptr);
    auto* fractionalField = ::EditorTesting::FindFirst<IntField>(*fractionalRow);
    ASSERT_NE(fractionalField, nullptr);

    TypeAndCommit(*fractionalField, "1");
    m_History.CommitPendingEdit();
    EXPECT_EQ(fractionalField->GetValue(), 2);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "fractional"), 2);

    TypeAndCommit(*fractionalField, "8");
    m_History.CommitPendingEdit();
    EXPECT_EQ(fractionalField->GetValue(), 7);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "fractional"), 7);

    // Single integer inside fractional bounds [1.9, 2.1] -> [2, 2].
    Label* pinnedLabel = ::EditorTesting::FindLabel(m_Root, "Pinned");
    UIElement* pinnedRow = ::EditorTesting::FindLabelRow(m_Root, "Pinned");
    ASSERT_NE(pinnedLabel, nullptr);
    ASSERT_NE(pinnedRow, nullptr);
    auto* pinnedField = ::EditorTesting::FindFirst<IntField>(*pinnedRow);
    ASSERT_NE(pinnedField, nullptr);

    ::EditorTesting::SendLabelMouse(*pinnedLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*pinnedLabel, kEventMouseMove, kFarDragRightPx);
    ::EditorTesting::SendLabelMouse(*pinnedLabel, kEventMouseUp, kFarDragRightPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(pinnedField->GetValue(), 2);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "pinned"), 2);

    TypeAndCommit(*pinnedField, "50");
    m_History.CommitPendingEdit();
    EXPECT_EQ(pinnedField->GetValue(), 2);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "pinned"), 2);

    // Fractional range [0.2, 0.8] contains no whole integer and collapses to the midpoint's nearest integer [1, 1].
    Label* betweenLabel = ::EditorTesting::FindLabel(m_Root, "Between");
    UIElement* betweenRow = ::EditorTesting::FindLabelRow(m_Root, "Between");
    ASSERT_NE(betweenLabel, nullptr);
    ASSERT_NE(betweenRow, nullptr);
    auto* betweenSlider = ::EditorTesting::FindFirst<Slider>(*betweenRow);
    auto* betweenField = ::EditorTesting::FindFirst<IntField>(*betweenRow);
    ASSERT_NE(betweenField, nullptr);
    ASSERT_NE(betweenSlider, nullptr);
    EXPECT_FLOAT_EQ(betweenSlider->GetMin(), 1.0f);
    EXPECT_FLOAT_EQ(betweenSlider->GetMax(), 1.0f);
    EXPECT_EQ(betweenField->GetValue(), 1);
    EXPECT_EQ(EditorText(*betweenField), "1");

    ::EditorTesting::SendLabelMouse(*betweenLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*betweenLabel, kEventMouseMove, kFarDragLeftPx);
    ::EditorTesting::SendLabelMouse(*betweenLabel, kEventMouseUp, kFarDragLeftPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(betweenField->GetValue(), 1);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "between"), 1);

    TypeAndCommit(*betweenField, "5");
    m_History.CommitPendingEdit();
    EXPECT_EQ(betweenField->GetValue(), 1);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "between"), 1);

    // Bounds past int32 limits clamp safely to [INT32_MIN, INT32_MAX] without overflow.
    Label* hugeLabel = ::EditorTesting::FindLabel(m_Root, "Huge");
    UIElement* hugeRow = ::EditorTesting::FindLabelRow(m_Root, "Huge");
    ASSERT_NE(hugeLabel, nullptr);
    ASSERT_NE(hugeRow, nullptr);
    auto* hugeField = ::EditorTesting::FindFirst<IntField>(*hugeRow);
    ASSERT_NE(hugeField, nullptr);

    ::EditorTesting::SendLabelMouse(*hugeLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*hugeLabel, kEventMouseMove, kFarDragRightPx);
    ::EditorTesting::SendLabelMouse(*hugeLabel, kEventMouseUp, kFarDragRightPx);
    m_History.CommitPendingEdit();
    EXPECT_EQ(hugeField->GetValue(), std::numeric_limits<int32_t>::max());
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "huge"), std::numeric_limits<int32_t>::max());

    TypeAndCommit(*hugeField, "-9999999999");
    m_History.CommitPendingEdit();
    EXPECT_EQ(hugeField->GetValue(), std::numeric_limits<int32_t>::min());
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "huge"), std::numeric_limits<int32_t>::min());
}

TEST_F(MaterialInspectorIntRangeTests, EscapeCancelsDragAndTypingWithoutRecordingUndoOrSaving)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("ranged_int.glsl", kRangedIntSurfaceShader, "RangedInt.material", kRangedIntMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* stepsProperty = table->Find("steps");
    ASSERT_NE(stepsProperty, nullptr);

    Label* stepsLabel = ::EditorTesting::FindLabel(m_Root, "Steps");
    UIElement* stepsRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(stepsLabel, nullptr);
    ASSERT_NE(stepsRow, nullptr);
    auto* stepsSlider = ::EditorTesting::FindFirst<Slider>(*stepsRow);
    auto* stepsField = ::EditorTesting::FindFirst<IntField>(*stepsRow);
    ASSERT_NE(stepsSlider, nullptr);
    ASSERT_NE(stepsField, nullptr);

    // Drag to upper bound then cancel: runtime lane, field, slider, and file return to 4 with zero disk I/O
    // and no open interactive undo edit.
    {
        const FileSystem::NoFileIoScope noFileIo;
        ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
        ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseMove, kFarDragRightPx);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);
        ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseCancel, kFarDragRightPx);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
    }
    EXPECT_EQ(stepsField->GetValue(), 4);
    EXPECT_EQ(EditorText(*stepsField), "4");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 4.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 4);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 4);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);

    // Type a new value then press Escape: restores 4 everywhere with zero disk I/O and no undo step.
    {
        const FileSystem::NoFileIoScope noFileIo;
        stepsField->OnFocusChanged(true);
        stepsField->SelectAll();
        stepsField->OnChar(static_cast<unsigned char>('7'));
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 7);
        stepsField->OnKey(Input::kKeyCode_Escape, 0, nullptr);
        stepsField->OnFocusChanged(false);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
    }
    EXPECT_EQ(stepsField->GetValue(), 4);
    EXPECT_EQ(EditorText(*stepsField), "4");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 4.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 4);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 4);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
}

TEST_F(MaterialInspectorIntRangeTests, MidPreviewInspectorRebuildFinalizesDragAndUndoRestoresPriorValue)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("ranged_int.glsl", kRangedIntSurfaceShader, "RangedInt.material", kRangedIntMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* stepsProperty = table->Find("steps");
    ASSERT_NE(stepsProperty, nullptr);

    Label* stepsLabel = ::EditorTesting::FindLabel(m_Root, "Steps");
    ASSERT_NE(stepsLabel, nullptr);
    {
        const FileSystem::NoFileIoScope noFileIo;
        ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseDown, 0.0f);
        ::EditorTesting::SendLabelMouse(*stepsLabel, kEventMouseMove, kFarDragRightPx);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);
    }

    // Real editor rebuild path (InspectorPanel::ClearContent): finalize the active drag, then rebuild.
    InspectorDrag::FinalizeAndClearLabelDragState();
    RebuildInspector();

    EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 8);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 8);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 8);

    UIElement* rebuiltRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(rebuiltRow, nullptr);
    auto* rebuiltSlider = ::EditorTesting::FindFirst<Slider>(*rebuiltRow);
    auto* rebuiltField = ::EditorTesting::FindFirst<IntField>(*rebuiltRow);
    ASSERT_NE(rebuiltSlider, nullptr);
    ASSERT_NE(rebuiltField, nullptr);
    EXPECT_EQ(rebuiltField->GetValue(), 8);
    EXPECT_FLOAT_EQ(rebuiltSlider->GetValue(), 8.0f);

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(ReadDocumentIntProperty(*m_Material, "steps"), 4);
    EXPECT_EQ(ReadSavedIntProperty(m_MaterialPath, "steps"), 4);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 4);
}

TEST_F(MaterialInspectorIntRangeTests, FractionalStoredIntTruncatesToMatchRuntimeCache)
{
    constexpr const char* kFractionalValueShader = R"(// @property int steps "Steps" default=4 range=1,8
// @property int bias "Bias" default=0 range=-8,8
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    return o;
}
)";
    constexpr const char* kFractionalValueMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "FractionalStoredInt",
  "lightingModel": "StandardPBR",
  "surfaceShader": "fractional_stored_int.glsl",
  "properties": {
    "steps": 3.6,
    "bias": -3.6
  },
  "textures": {}
}
)";

    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect(
        "fractional_stored_int.glsl", kFractionalValueShader, "FractionalStoredInt.material",
        kFractionalValueMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* stepsProperty = table->Find("steps");
    const Rendering::ShaderProperty* biasProperty = table->Find("bias");
    ASSERT_NE(stepsProperty, nullptr);
    ASSERT_NE(biasProperty, nullptr);

    UIElement* stepsRow = ::EditorTesting::FindLabelRow(m_Root, "Steps");
    ASSERT_NE(stepsRow, nullptr);
    auto* stepsSlider = ::EditorTesting::FindFirst<Slider>(*stepsRow);
    auto* stepsField = ::EditorTesting::FindFirst<IntField>(*stepsRow);
    ASSERT_NE(stepsSlider, nullptr);
    ASSERT_NE(stepsField, nullptr);
    EXPECT_EQ(stepsField->GetValue(), 3);
    EXPECT_EQ(EditorText(*stepsField), "3");
    EXPECT_FLOAT_EQ(stepsSlider->GetValue(), 3.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), stepsProperty->ByteOffset), 3);

    UIElement* biasRow = ::EditorTesting::FindLabelRow(m_Root, "Bias");
    ASSERT_NE(biasRow, nullptr);
    auto* biasSlider = ::EditorTesting::FindFirst<Slider>(*biasRow);
    auto* biasField = ::EditorTesting::FindFirst<IntField>(*biasRow);
    ASSERT_NE(biasSlider, nullptr);
    ASSERT_NE(biasField, nullptr);
    EXPECT_EQ(biasField->GetValue(), -3);
    EXPECT_EQ(EditorText(*biasField), "-3");
    EXPECT_FLOAT_EQ(biasSlider->GetValue(), -3.0f);
    EXPECT_EQ(ReadInt32Lane(*FindRuntimeMaterial(), biasProperty->ByteOffset), -3);
}

} // namespace
