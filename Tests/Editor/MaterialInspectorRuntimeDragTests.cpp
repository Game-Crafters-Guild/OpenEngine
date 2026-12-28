// Runtime parameter-cache updates during continuous label drags in the material inspector:
// declared int properties land as raw int32 bits matching the saved-value path, undeclared custom
// int properties stay float-coerced, and vertex-modifier tables overlay fixed lanes cleanly.

#include "Assets/MaterialAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/MaterialInspector.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialPropertyBinding.h"
#include "ScopedRenderingLoop.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Controls/FloatField.h"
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
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

constexpr const char* kDeclaredSurfaceShader = R"(// @property color baseColor default=1,1,1,1
// @property float opacity default=1 range=0,1
// @property float roughness default=0.5
// @property int layers default=2
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    o.baseColor = Props.baseColor;
    o.roughness = Props.roughness;
    return o;
}
)";

constexpr const char* kDeclaredMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "DeclaredDrag",
  "lightingModel": "StandardPBR",
  "surfaceShader": "declared_int.glsl",
  "properties": {
    "baseColor": [0.8, 0.4, 0.2, 1.0],
    "opacity": 1.0,
    "roughness": 0.5,
    "layers": 2
  },
  "textures": {}
}
)";

constexpr const char* kLegacyMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "LegacyDrag",
  "lightingModel": "StandardPBR",
  "properties": {
    "roughness": 0.5,
    "triplanarTilingTop": 1
  },
  "textures": {}
}
)";

constexpr const char* kModifierShader = R"(// @property int waveCount default=1
void ModifyVertex(inout VertexInput vertex)
{
}
)";

constexpr const char* kModifierOverlayMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "ModifierOverlayDrag",
  "lightingModel": "StandardPBR",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "vertexModifier": "wave_mod.glsl",
  "properties": {
    "roughness": 0.5,
    "waveCount": 1,
    "triplanarTilingTop": 1
  },
  "textures": {}
}
)";

uint32_t ReadRawWord(const Engine::Renderer::Material& material, uint32_t byteOffset)
{
    uint32_t word = 0u;
    std::memcpy(&word, material.GetCacheData() + byteOffset, sizeof(word));
    return word;
}

int32_t ReadInt32Lane(const Engine::Renderer::Material& material, uint32_t byteOffset)
{
    int32_t value = 0;
    std::memcpy(&value, material.GetCacheData() + byteOffset, sizeof(value));
    return value;
}

float ReadFloatLane(const Engine::Renderer::Material& material, uint32_t byteOffset)
{
    float value = 0.0f;
    std::memcpy(&value, material.GetCacheData() + byteOffset, sizeof(value));
    return value;
}

float DragPositionForIntTarget(int startValue, int targetValue)
{
    return static_cast<float>(targetValue - startValue) / InspectorDrag::kInspectorDragIntSensitivity;
}

class MaterialInspectorRuntimeDragTests : public GameEngine::EditorTesting::SharedEditorEngineTest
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

    Engine::Renderer::Material* LoadAndInspect(std::string_view fileName, std::string_view materialJson)
    {
        const std::filesystem::path materialPath = m_TempDir.Path() / std::string(fileName);
        if (!FileSystem::ReplaceFileContents(materialPath, materialJson))
            return nullptr;
        m_Material = std::make_unique<MaterialAsset>(GUID::Generate(), materialPath);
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

        m_Root.RemoveAllChildren();
        BuildMaterialInspectorUI(&m_Root, m_Material.get(), {}, {}, &m_History);
        return runtimeMaterial;
    }

    TestUtils::ScopedTempDir m_TempDir{TestUtils::MakeUniqueTempDirectory("ge_material_inspector_int_drag")};
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_RenderServices;
    std::optional<GameEngine::EditorTesting::ScopedRenderingLoop> m_RenderingLoop;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
    UIElement m_Root;
};

TEST_F(MaterialInspectorRuntimeDragTests, DeclaredIntDragWritesIntBitsAndMatchesSavedValue)
{
    ASSERT_TRUE(FileSystem::ReplaceFileContents(m_TempDir.Path() / "declared_int.glsl", kDeclaredSurfaceShader));
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect("Declared.material", kDeclaredMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    ASSERT_TRUE(table->HasSurfaceDeclarations);
    const Rendering::ShaderProperty* layersProperty = table->Find("layers");
    ASSERT_NE(layersProperty, nullptr);
    ASSERT_TRUE(layersProperty->HasLane);
    ASSERT_EQ(ReadInt32Lane(*runtimeMaterial, layersProperty->ByteOffset), 2);

    Label* label = ::EditorTesting::FindLabel(m_Root, "Layers");
    ASSERT_NE(label, nullptr);
    UIElement* row = ::EditorTesting::FindLabelRow(m_Root, "Layers");
    ASSERT_NE(row, nullptr);
    auto* field = ::EditorTesting::FindFirst<IntField>(*row);
    ASSERT_NE(field, nullptr);
    constexpr int kStartValue = 2;
    ASSERT_EQ(field->GetValue(), kStartValue);

    ::EditorTesting::SendLabelMouse(*label, kEventMouseDown, 0.0f);

    const int targets[] = {1, 0, -7, 42};
    float lastPositionX = 0.0f;
    for (const int target : targets)
    {
        const uint32_t revisionBefore = runtimeMaterial->GetContentRevision();
        const uint64_t epochBefore = Engine::Renderer::Material::GetGlobalContentEpoch();
        lastPositionX = DragPositionForIntTarget(kStartValue, target);
        ::EditorTesting::SendLabelMouse(*label, kEventMouseMove, lastPositionX);
        ASSERT_EQ(field->GetValue(), target) << "drag did not land on target int value";

        EXPECT_EQ(ReadInt32Lane(*runtimeMaterial, layersProperty->ByteOffset), target)
            << "declared int drag wrote wrong lane bits for " << target;
        const uint32_t expectedWord = static_cast<uint32_t>(static_cast<int32_t>(target));
        EXPECT_EQ(ReadRawWord(*runtimeMaterial, layersProperty->ByteOffset), expectedWord);
        EXPECT_GT(runtimeMaterial->GetContentRevision(), revisionBefore);
        EXPECT_GT(Engine::Renderer::Material::GetGlobalContentEpoch(), epochBefore);

        // Repeating the same drag value leaves the content revision unchanged.
        const uint32_t revisionAfter = runtimeMaterial->GetContentRevision();
        ::EditorTesting::SendLabelMouse(*label, kEventMouseMove, lastPositionX);
        EXPECT_EQ(runtimeMaterial->GetContentRevision(), revisionAfter);
    }

    const uint32_t liveWordAtEnd = ReadRawWord(*runtimeMaterial, layersProperty->ByteOffset);
    ::EditorTesting::SendLabelMouse(*label, kEventMouseUp, lastPositionX);
    EXPECT_EQ(ReadRawWord(*runtimeMaterial, layersProperty->ByteOffset), liveWordAtEnd)
        << "live drag bytes differ from saved-value application";
    EXPECT_EQ(ReadInt32Lane(*runtimeMaterial, layersProperty->ByteOffset), 42);
}

TEST_F(MaterialInspectorRuntimeDragTests, DeclaredFloatAndOpacityDragUpdateRuntimeLanesAndBaseColorAlpha)
{
    ASSERT_TRUE(FileSystem::ReplaceFileContents(m_TempDir.Path() / "declared_int.glsl", kDeclaredSurfaceShader));
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect("DeclaredFloat.material", kDeclaredMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* roughnessProperty = table->Find("roughness");
    const Rendering::ShaderProperty* opacityProperty = table->Find("opacity");
    const Rendering::ShaderProperty* baseColorProperty = table->Find("baseColor");
    ASSERT_NE(roughnessProperty, nullptr);
    ASSERT_NE(opacityProperty, nullptr);
    ASSERT_NE(baseColorProperty, nullptr);

    Label* roughnessLabel = ::EditorTesting::FindLabel(m_Root, "Roughness");
    ASSERT_NE(roughnessLabel, nullptr);
    UIElement* roughnessRow = ::EditorTesting::FindLabelRow(m_Root, "Roughness");
    ASSERT_NE(roughnessRow, nullptr);
    auto* roughnessField = ::EditorTesting::FindFirst<FloatField>(*roughnessRow);
    ASSERT_NE(roughnessField, nullptr);
    const uint32_t revisionBeforeRoughness = runtimeMaterial->GetContentRevision();
    ::EditorTesting::SendLabelMouse(*roughnessLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*roughnessLabel, kEventMouseMove, 10.0f);
    EXPECT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, roughnessProperty->ByteOffset), roughnessField->GetValue());
    EXPECT_GT(runtimeMaterial->GetContentRevision(), revisionBeforeRoughness);
    InspectorDrag::ClearLabelDragState();

    Label* opacityLabel = ::EditorTesting::FindLabel(m_Root, "Opacity");
    ASSERT_NE(opacityLabel, nullptr);
    UIElement* opacityRow = ::EditorTesting::FindLabelRow(m_Root, "Opacity");
    ASSERT_NE(opacityRow, nullptr);
    auto* opacitySlider = ::EditorTesting::FindFirst<Slider>(*opacityRow);
    ASSERT_NE(opacitySlider, nullptr);
    ::EditorTesting::SendLabelMouse(*opacityLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*opacityLabel, kEventMouseMove, -120.0f);
    const float draggedOpacity = opacitySlider->GetValue();
    ASSERT_LT(draggedOpacity, 0.99f);
    EXPECT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, opacityProperty->ByteOffset), draggedOpacity);
    EXPECT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, baseColorProperty->ByteOffset + 12u), draggedOpacity);
    InspectorDrag::ClearLabelDragState();
}

TEST_F(MaterialInspectorRuntimeDragTests, LegacySurfaceCustomIntDragCoercesToFloatLane)
{
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect("Legacy.material", kLegacyMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    ASSERT_EQ(runtimeMaterial->GetDeclaredProperties(), nullptr);

    const Rendering::LegacyMaterialLane* tilingLane = Rendering::FindLegacyMaterialLane("triplanarTilingTop");
    ASSERT_NE(tilingLane, nullptr);
    const uint32_t tilingOffset = Rendering::LegacyLaneByteOffset(*tilingLane);
    ASSERT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, tilingOffset), 1.0f);

    const std::string labelText = Rendering::MaterialPropertyBinding::PropertyKeyLabel("triplanarTilingTop");
    Label* label = ::EditorTesting::FindLabel(m_Root, labelText);
    ASSERT_NE(label, nullptr);
    UIElement* row = ::EditorTesting::FindLabelRow(m_Root, labelText);
    ASSERT_NE(row, nullptr);
    auto* field = ::EditorTesting::FindFirst<IntField>(*row);
    ASSERT_NE(field, nullptr);
    ASSERT_EQ(field->GetValue(), 1);

    ::EditorTesting::SendLabelMouse(*label, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*label, kEventMouseMove, DragPositionForIntTarget(1, 2));
    ASSERT_EQ(field->GetValue(), 2);
    EXPECT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, tilingOffset), 2.0f);
    EXPECT_EQ(ReadRawWord(*runtimeMaterial, tilingOffset), 0x40000000u);
    InspectorDrag::ClearLabelDragState();
}

TEST_F(MaterialInspectorRuntimeDragTests, ModifierOnlyDeclaredTableRoutesModifierIntAsIntBitsAndLegacyAsFloat)
{
    ASSERT_TRUE(FileSystem::ReplaceFileContents(m_TempDir.Path() / "wave_mod.glsl", kModifierShader));
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("ModifierOverlay.material", kModifierOverlayMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    ASSERT_FALSE(table->HasSurfaceDeclarations);

    const Rendering::ShaderProperty* waveProperty = table->Find("waveCount");
    ASSERT_NE(waveProperty, nullptr);
    ASSERT_TRUE(waveProperty->HasLane);
    ASSERT_EQ(ReadInt32Lane(*runtimeMaterial, waveProperty->ByteOffset), 1);

    const Rendering::LegacyMaterialLane* tilingLane = Rendering::FindLegacyMaterialLane("triplanarTilingTop");
    ASSERT_NE(tilingLane, nullptr);
    const uint32_t tilingOffset = Rendering::LegacyLaneByteOffset(*tilingLane);
    ASSERT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, tilingOffset), 1.0f);

    const std::string waveLabelText = Rendering::MaterialPropertyBinding::PropertyKeyLabel("waveCount");
    Label* waveLabel = ::EditorTesting::FindLabel(m_Root, waveLabelText);
    ASSERT_NE(waveLabel, nullptr);
    UIElement* waveRow = ::EditorTesting::FindLabelRow(m_Root, waveLabelText);
    ASSERT_NE(waveRow, nullptr);
    auto* waveField = ::EditorTesting::FindFirst<IntField>(*waveRow);
    ASSERT_NE(waveField, nullptr);
    const float waveDragPositionX = DragPositionForIntTarget(1, 3);
    ::EditorTesting::SendLabelMouse(*waveLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*waveLabel, kEventMouseMove, waveDragPositionX);
    ASSERT_EQ(waveField->GetValue(), 3);
    EXPECT_EQ(ReadInt32Lane(*runtimeMaterial, waveProperty->ByteOffset), 3);
    EXPECT_EQ(ReadRawWord(*runtimeMaterial, waveProperty->ByteOffset), 0x00000003u);

    // Repeating the same drag coordinate keeps raw int bits and leaves content revision unchanged.
    const uint32_t waveRevisionAfter = runtimeMaterial->GetContentRevision();
    ::EditorTesting::SendLabelMouse(*waveLabel, kEventMouseMove, waveDragPositionX);
    EXPECT_EQ(ReadInt32Lane(*runtimeMaterial, waveProperty->ByteOffset), 3);
    EXPECT_EQ(ReadRawWord(*runtimeMaterial, waveProperty->ByteOffset), 0x00000003u);
    EXPECT_EQ(runtimeMaterial->GetContentRevision(), waveRevisionAfter);
    InspectorDrag::ClearLabelDragState();

    const std::string tilingLabelText = Rendering::MaterialPropertyBinding::PropertyKeyLabel("triplanarTilingTop");
    Label* tilingLabel = ::EditorTesting::FindLabel(m_Root, tilingLabelText);
    ASSERT_NE(tilingLabel, nullptr);
    UIElement* tilingRow = ::EditorTesting::FindLabelRow(m_Root, tilingLabelText);
    ASSERT_NE(tilingRow, nullptr);
    auto* tilingField = ::EditorTesting::FindFirst<IntField>(*tilingRow);
    ASSERT_NE(tilingField, nullptr);
    ::EditorTesting::SendLabelMouse(*tilingLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*tilingLabel, kEventMouseMove, DragPositionForIntTarget(1, 2));
    ASSERT_EQ(tilingField->GetValue(), 2);
    EXPECT_FLOAT_EQ(ReadFloatLane(*runtimeMaterial, tilingOffset), 2.0f);
    EXPECT_EQ(ReadRawWord(*runtimeMaterial, tilingOffset), 0x40000000u);
    InspectorDrag::ClearLabelDragState();
}

} // namespace
