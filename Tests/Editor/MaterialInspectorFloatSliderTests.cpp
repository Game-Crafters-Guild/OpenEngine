// Ranged float slider rows in the Material Inspector reset to their declared default on label
// double-click (not the initial value when the inspector opened) and cancel label drags, slider
// drags, and typed edits on Escape without saving, rebuilding, or recording an undo step.

#include "Assets/MaterialAsset.h"
#include "Editor/Materials/MaterialFileReadQueueForTests.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "Input/KeyCodes.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/MaterialInspector.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "ScopedRenderingLoop.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UIElementSearch.h"
#include "UIMouseEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace
{
namespace FloatSliderTest
{

using namespace GameEngine;

constexpr const char* kWatchedClass = "test-watched";
constexpr float kLabelDragDeltaLeftPx = -180.0f;

constexpr const char* kBuiltInNonDefaultMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "BuiltInFloatSliders",
  "lightingModel": "StandardPBR",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "alphaMode": "Mask",
  "properties": {
    "baseColor": [0.8, 0.8, 0.8, 1.0],
    "roughness": 0.85,
    "metallic": 0.75,
    "alphaCutoff": 0.8,
    "emissiveExposureWeight": 0.25,
    "enableClearCoat": true,
    "clearCoatIor": 2.1,
    "enableAnisotropy": true,
    "anisotropy": -0.6,
    "anisotropyRotation": 1.5,
    "enableTransmission": true,
    "enableTransmissionThick": true,
    "refractionDistance": 3.25,
    "attenuationDistance": 2.75,
    "enableIridescence": true,
    "thinFilmThickness": 1200.0,
    "reliefDepth": 0.035,
    "hexTiling": false,
    "hexBlend": 0.2,
    "hexRotation": 0.25
  },
  "textures": {
    "heightMap": "3f2a8c1e-5b7d-4e9a-8c6f-1d2e3f4a5b6c"
  }
}
)";

constexpr const char* kBuiltInCancelMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "BuiltInCancel",
  "lightingModel": "StandardPBR",
  "alphaMode": "Mask",
  "properties": {
    "baseColor": [0.8, 0.8, 0.8, 1.0],
    "roughness": 0.85
  },
  "textures": {}
}
)";

constexpr const char* kUnlitMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "UnlitFlame",
  "lightingModel": "Unlit",
  "surfaceShader": "Surfaces/unlit_solid.glsl",
  "properties": {
    "baseColor": [1.0, 1.0, 1.0, 1.0]
  },
  "textures": {}
}
)";

constexpr const char* kDeclaredFloatSurfaceShader = R"(// @property float density "Density" default=0.35 range=0,1
// @property float shifted "Shifted" default=0.5 range=2,6
// @property float highDefault "High Default" default=9 range=1,4
// @property float midRange "Mid Range" default=10 range=5,20
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    o.roughness = Props.density;
    return o;
}
)";

constexpr const char* kDeclaredFloatMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "DeclaredFloatSliders",
  "lightingModel": "StandardPBR",
  "surfaceShader": "declared_float.glsl",
  "properties": {
    "density": 0.85,
    "shifted": 5.0,
    "highDefault": 2.5,
    "midRange": 10.0
  },
  "textures": {}
}
)";

float ReadFloatLane(const Engine::Renderer::Material& material, uint32_t byteOffset)
{
    float value = 0.0f;
    std::memcpy(&value, material.GetCacheData() + byteOffset, sizeof(value));
    return value;
}

uint32_t LegacyLaneOffset(std::string_view key)
{
    const Rendering::LegacyMaterialLane* lane = Rendering::FindLegacyMaterialLane(key);
    EXPECT_NE(lane, nullptr) << key;
    return lane ? Rendering::LegacyLaneByteOffset(*lane) : 0u;
}

std::string ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

float ReadSavedFloatProperty(const std::filesystem::path& materialPath, const std::string& key)
{
    const nlohmann::json parsed = nlohmann::json::parse(ReadFileBytes(materialPath));
    return parsed.at("properties").at(key).get<float>();
}

float ReadDocumentFloatProperty(const MaterialAsset& material, const std::string& key)
{
    return std::get<float>(material.GetDocument().properties.at(key));
}

std::string EditorText(const FloatField& field)
{
    for (const auto& child : field.GetChildren())
    {
        if (const auto* editor = dynamic_cast<const TextInput*>(child.get()))
            return editor->GetValue();
    }
    return {};
}

void TypeAndCommit(FloatField& field, std::string_view text)
{
    field.OnFocusChanged(true);
    field.SelectAll();
    for (const char ch : text)
        field.OnChar(static_cast<unsigned char>(ch));
    field.OnKey(Input::kKeyCode_Enter, 0, nullptr);
    field.OnFocusChanged(false);
}

struct SliderRowControls
{
    UIElement* Row = nullptr;
    Label* RowLabel = nullptr;
    Slider* SliderControl = nullptr;
    FloatField* FieldControl = nullptr;
};

SliderRowControls FindSliderRow(UIElement& root, std::string_view labelText)
{
    if (auto* label = dynamic_cast<Label*>(&root);
        label && label->HasClass("inspector-label") && label->GetText() == labelText)
    {
        UIElement* parent = label->GetParent();
        UIElement* row = (parent && parent->HasClass("inspector-label-cell")) ? parent->GetParent() : parent;
        if (row)
        {
            if (auto* slider = ::EditorTesting::FindFirst<Slider>(*row))
                return SliderRowControls{row, label, slider, ::EditorTesting::FindFirst<FloatField>(*row)};
        }
    }
    for (const auto& child : root.GetChildren())
    {
        if (const SliderRowControls found = FindSliderRow(*child, labelText); found.SliderControl)
            return found;
    }
    return {};
}

void DoubleClickLabel(Label& label)
{
    ::EditorTesting::SendLabelMouse(label, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(label, kEventMouseUp, 0.0f);
    ::EditorTesting::SendLabelMouse(label, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(label, kEventMouseUp, 0.0f);
}

void SendSliderPress(Slider& slider, float x)
{
    UIEvent event{};
    event.Id = kEventMouseDown;
    event.Target = &slider;
    event.CurrentTarget = &slider;
    event.Button = Input::kMouseButton_Left;
    event.X = x;
    event.Y = 12.0f;
    slider.DispatchEvent(event);
}

void SendSliderCancel(Slider& slider)
{
    UIEvent event{};
    event.Id = kEventMouseCancel;
    event.Target = &slider;
    event.CurrentTarget = &slider;
    event.CancelCause = PointerCancelCause::Escape;
    slider.DispatchEvent(event);
}

class ScopedMaterialFileReadQueue
{
public:
    explicit ScopedMaterialFileReadQueue(FileSystem::FileReadQueue* queue)
    {
        Editor::MaterialRows::SetFileReadQueueForTests(queue);
    }
    ~ScopedMaterialFileReadQueue() { Editor::MaterialRows::SetFileReadQueueForTests(std::nullopt); }
    ScopedMaterialFileReadQueue(const ScopedMaterialFileReadQueue&) = delete;
    ScopedMaterialFileReadQueue& operator=(const ScopedMaterialFileReadQueue&) = delete;
};

class ErrorLineCounter
{
public:
    explicit ErrorLineCounter(std::string needle) : m_Needle(std::move(needle))
    {
        Logger::Log::Initialize({Logger::LogLevel::Debug, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback([this](const Logger::LogMessage& message) {
            if (message.Level == Logger::LogLevel::Error && message.Message.find(m_Needle) != std::string::npos)
                ++m_Count;
        });
    }
    ~ErrorLineCounter() { m_Sink->UnregisterCallback(m_CallbackId); }

    int Lines() const
    {
        Logger::Log::Flush();
        return m_Count.load();
    }

private:
    std::string m_Needle;
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    std::atomic<int> m_Count{0};
};

class MaterialInspectorFloatSliderTests : public GameEngine::EditorTesting::SharedEditorEngineTest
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

        m_Ui = std::make_unique<UIManager>(nullptr);
        auto root = std::make_unique<UIElement>();
        m_Root = root.get();
        m_Ui->SetRoot(std::move(root));
        m_Ui->OnMouseMove(-100.0f, -100.0f);
    }

    void TearDown() override
    {
        InspectorDrag::ClearLabelDragState();
        if (m_Ui)
            m_Ui->OnMouseButton(0, false);
        m_Ui.reset();
        m_Root = nullptr;
        m_History.Clear();
        m_Material.reset();
        m_RenderingLoop.reset();
        if (m_Device)
            m_RenderServices.Shutdown();
    }

    Engine::Renderer::Material* LoadAndInspect(std::string_view materialFileName, std::string_view materialJson,
                                               std::string_view shaderFileName = {},
                                               std::string_view shaderSource = {})
    {
        if (!shaderFileName.empty())
        {
            if (!FileSystem::ReplaceFileContents(m_TempDir.Path() / std::string(shaderFileName), shaderSource))
                return nullptr;
        }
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
        m_Root->RemoveAllChildren();
        BuildMaterialInspectorUI(m_Root, m_Material.get(), {}, {}, &m_History);
    }

    void Settle()
    {
        if (m_Ui && m_Ui->GetDispatcher())
            m_Ui->GetDispatcher()->Drain();
    }

    Engine::Renderer::Material* FindRuntimeMaterial()
    {
        return m_Material ? m_RenderServices.Materials().Registry().Find(m_Material->GetGUID()) : nullptr;
    }

    // Drives label drag, slider track drag, and FloatField typing on one ranged float row and
    // cancels each with Escape, verifying controls, runtime lane, file, rebuild, and undo state.
    void VerifyAllCancelPathsOnRow(const std::string& rowLabel, const std::string& propKey, float startValue,
                                   uint32_t laneOffset, std::string_view typedPreviewText, float typedPreviewValue)
    {
        const std::string initialBytes = ReadFileBytes(m_MaterialPath);

        // 1. Label drag + Escape (kEventMouseCancel).
        {
            Label* label = ::EditorTesting::FindLabel(*m_Root, rowLabel);
            UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(label, nullptr) << rowLabel;
            ASSERT_NE(row, nullptr) << rowLabel;
            auto* slider = ::EditorTesting::FindFirst<Slider>(*row);
            auto* field = ::EditorTesting::FindFirst<FloatField>(*row);
            ASSERT_NE(slider, nullptr) << rowLabel;
            ASSERT_NE(field, nullptr) << rowLabel;
            ASSERT_FLOAT_EQ(slider->GetValue(), startValue);
            ASSERT_FLOAT_EQ(field->GetValue(), startValue);

            m_Ui->OnMouseButton(0, true);
            ::EditorTesting::SendLabelMouse(*label, kEventMouseDown, 0.0f);
            ::EditorTesting::SendLabelMouse(*label, kEventMouseMove, kLabelDragDeltaLeftPx);
            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            const float previewed = slider->GetValue();
            ASSERT_NE(previewed, startValue);
            EXPECT_FLOAT_EQ(field->GetValue(), previewed);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), previewed);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);

            slider->AddClass(kWatchedClass);
            {
                const ErrorLineCounter saveErrors("Material:");
                {
                    const ScopedMaterialFileReadQueue noReads(nullptr);
                    const FileSystem::NoFileIoScope noFileIo;
                    ::EditorTesting::SendLabelMouse(*label, kEventMouseCancel, kLabelDragDeltaLeftPx);
                    m_Ui->OnMouseButton(0, false);
                    Settle();
                }
                EXPECT_EQ(saveErrors.Lines(), 0) << "label drag cancel must not save or touch disk";
            }

            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            EXPECT_EQ(m_History.GetUndoCount(), 0u);
            UIElement* rowAfter = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(rowAfter, nullptr);
            auto* sliderAfter = ::EditorTesting::FindFirst<Slider>(*rowAfter);
            auto* fieldAfter = ::EditorTesting::FindFirst<FloatField>(*rowAfter);
            ASSERT_NE(sliderAfter, nullptr);
            ASSERT_NE(fieldAfter, nullptr);
            EXPECT_TRUE(sliderAfter->HasClass(kWatchedClass)) << "label drag cancel must not trigger SaveReloadRebuild";
            EXPECT_FLOAT_EQ(sliderAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(fieldAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), startValue);
            EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), startValue);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);
            sliderAfter->RemoveClass(kWatchedClass);
        }

        // 2. Slider track drag + Escape (kEventMouseCancel on Slider).
        {
            UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(row, nullptr) << rowLabel;
            auto* slider = ::EditorTesting::FindFirst<Slider>(*row);
            auto* field = ::EditorTesting::FindFirst<FloatField>(*row);
            ASSERT_NE(slider, nullptr) << rowLabel;
            ASSERT_NE(field, nullptr) << rowLabel;

            UILayoutAccess::SetLastLayoutRect(*slider, 0.0f, 0.0f, 200.0f, 24.0f);
            SendSliderPress(*slider, 20.0f);
            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            const float previewed = slider->GetValue();
            ASSERT_NE(previewed, startValue);
            EXPECT_FLOAT_EQ(field->GetValue(), previewed);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), previewed);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);

            slider->AddClass(kWatchedClass);
            {
                const ErrorLineCounter saveErrors("Material:");
                {
                    const ScopedMaterialFileReadQueue noReads(nullptr);
                    const FileSystem::NoFileIoScope noFileIo;
                    SendSliderCancel(*slider);
                    Settle();
                }
                EXPECT_EQ(saveErrors.Lines(), 0) << "slider drag cancel must not save or touch disk";
            }

            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            EXPECT_EQ(m_History.GetUndoCount(), 0u);
            UIElement* rowAfter = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(rowAfter, nullptr);
            auto* sliderAfter = ::EditorTesting::FindFirst<Slider>(*rowAfter);
            auto* fieldAfter = ::EditorTesting::FindFirst<FloatField>(*rowAfter);
            ASSERT_NE(sliderAfter, nullptr);
            ASSERT_NE(fieldAfter, nullptr);
            EXPECT_TRUE(sliderAfter->HasClass(kWatchedClass)) << "slider drag cancel must not trigger SaveReloadRebuild";
            EXPECT_FLOAT_EQ(sliderAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(fieldAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), startValue);
            EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), startValue);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);
            sliderAfter->RemoveClass(kWatchedClass);
        }

        // 3. FloatField typing + Escape (kKeyCode_Escape on FloatField).
        {
            UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(row, nullptr) << rowLabel;
            auto* slider = ::EditorTesting::FindFirst<Slider>(*row);
            auto* field = ::EditorTesting::FindFirst<FloatField>(*row);
            ASSERT_NE(slider, nullptr) << rowLabel;
            ASSERT_NE(field, nullptr) << rowLabel;

            field->OnFocusChanged(true);
            field->SelectAll();
            for (const char ch : typedPreviewText)
                field->OnChar(static_cast<unsigned char>(ch));
            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            EXPECT_FLOAT_EQ(slider->GetValue(), typedPreviewValue);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), typedPreviewValue);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);

            slider->AddClass(kWatchedClass);
            {
                const ErrorLineCounter saveErrors("Material:");
                {
                    const ScopedMaterialFileReadQueue noReads(nullptr);
                    const FileSystem::NoFileIoScope noFileIo;
                    field->OnKey(Input::kKeyCode_Escape, 0, nullptr);
                    field->OnFocusChanged(false);
                    Settle();
                }
                EXPECT_EQ(saveErrors.Lines(), 0) << "float field Escape must not save or touch disk";
            }

            EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
            EXPECT_EQ(m_History.GetUndoCount(), 0u);
            UIElement* rowAfter = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
            ASSERT_NE(rowAfter, nullptr);
            auto* sliderAfter = ::EditorTesting::FindFirst<Slider>(*rowAfter);
            auto* fieldAfter = ::EditorTesting::FindFirst<FloatField>(*rowAfter);
            ASSERT_NE(sliderAfter, nullptr);
            ASSERT_NE(fieldAfter, nullptr);
            EXPECT_TRUE(sliderAfter->HasClass(kWatchedClass)) << "float field Escape must not trigger SaveReloadRebuild";
            EXPECT_FLOAT_EQ(sliderAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(fieldAfter->GetValue(), startValue);
            EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), startValue);
            EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), startValue);
            EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);
            sliderAfter->RemoveClass(kWatchedClass);
        }
    }

    // Verifies that after Escape cancels an interactive preview, a subsequent Preview -> Commit
    // opens no interactive edit during preview, writes disk on commit, and round-trips through Undo and Redo.
    void VerifyPostCancelCommitUndoRedo(const std::string& rowLabel, const std::string& propKey, float startValue,
                                        uint32_t laneOffset, std::string_view commitText, float committedValue)
    {
        UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, rowLabel);
        ASSERT_NE(row, nullptr) << rowLabel;
        auto* slider = ::EditorTesting::FindFirst<Slider>(*row);
        auto* field = ::EditorTesting::FindFirst<FloatField>(*row);
        ASSERT_NE(slider, nullptr) << rowLabel;
        ASSERT_NE(field, nullptr) << rowLabel;

        const std::size_t undoCountBefore = m_History.GetUndoCount();
        field->OnFocusChanged(true);
        field->SelectAll();
        for (const char ch : commitText)
            field->OnChar(static_cast<unsigned char>(ch));
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit()) << rowLabel;
        EXPECT_FLOAT_EQ(slider->GetValue(), committedValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), committedValue) << rowLabel;

        field->OnKey(Input::kKeyCode_Enter, 0, nullptr);
        field->OnFocusChanged(false);
        m_History.CommitPendingEdit();
        Settle();

        EXPECT_FALSE(m_History.HasOpenInteractiveEdit()) << rowLabel;
        EXPECT_EQ(m_History.GetUndoCount(), undoCountBefore + 1u) << rowLabel;
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), committedValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, propKey), committedValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), committedValue) << rowLabel;

        ASSERT_TRUE(m_History.CanUndo()) << rowLabel;
        m_History.Undo();
        Settle();
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), startValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, propKey), startValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), startValue) << rowLabel;

        ASSERT_TRUE(m_History.CanRedo()) << rowLabel;
        m_History.Redo();
        Settle();
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, propKey), committedValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, propKey), committedValue) << rowLabel;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), committedValue) << rowLabel;
    }

    TestUtils::ScopedTempDir m_TempDir{TestUtils::MakeUniqueTempDirectory("ge_material_inspector_float_slider")};
    std::filesystem::path m_MaterialPath;
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_RenderServices;
    std::optional<GameEngine::EditorTesting::ScopedRenderingLoop> m_RenderingLoop;
    std::unique_ptr<UIManager> m_Ui;
    UIElement* m_Root = nullptr;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
};

TEST_F(MaterialInspectorFloatSliderTests, BuiltInRangedFloatLabelDoubleClickResetsToDeclaredDefault)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("BuiltInFloatSliders.material", kBuiltInNonDefaultMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);

    struct BuiltInResetCase
    {
        const char* LabelText;
        const char* PropertyKey;
        float InitialValue;
        float ExpectedDefault;
    };
    const BuiltInResetCase cases[] = {
        {"Roughness", "roughness", 0.85f, 0.5f},
        {"Metallic", "metallic", 0.75f, 0.0f},
        {"Alpha Cutoff", "alphaCutoff", 0.8f, kDefaultAlphaCutoff},
        {"Emissive Exposure Weight", "emissiveExposureWeight", 0.25f, kDefaultEmissiveExposureWeight},
        {"Anisotropy", "anisotropy", -0.6f, 0.5f},
        {"Anisotropy Rotation", "anisotropyRotation", 1.5f, 0.0f},
        {"Refraction Distance", "refractionDistance", 3.25f, 1.0f},
        {"Attenuation Distance", "attenuationDistance", 2.75f, 0.0f},
        {"Clear Coat IOR", "clearCoatIor", 2.1f, 1.5f},
        {"Film Thickness (nm)", "thinFilmThickness", 1200.0f, 300.0f},
        {"Relief Depth", "reliefDepth", 0.035f, kDefaultReliefDepth},
        {"Hex Blend", "hexBlend", 0.2f, 0.5f},
        {"Hex Rotation", "hexRotation", 0.25f, 1.0f},
    };

    for (const BuiltInResetCase& testCase : cases)
    {
        const SliderRowControls controls = FindSliderRow(*m_Root, testCase.LabelText);
        Label* label = controls.RowLabel;
        Slider* slider = controls.SliderControl;
        FloatField* field = controls.FieldControl;
        ASSERT_NE(label, nullptr) << testCase.LabelText;
        ASSERT_NE(slider, nullptr) << testCase.LabelText;
        ASSERT_NE(field, nullptr) << testCase.LabelText;
        ASSERT_FLOAT_EQ(slider->GetValue(), testCase.InitialValue) << testCase.LabelText;
        ASSERT_FLOAT_EQ(field->GetValue(), testCase.InitialValue) << testCase.LabelText;

        const uint32_t laneOffset = LegacyLaneOffset(testCase.PropertyKey);
        const std::size_t undoCountBefore = m_History.GetUndoCount();

        DoubleClickLabel(*label);
        m_History.CommitPendingEdit();

        EXPECT_FLOAT_EQ(slider->GetValue(), testCase.ExpectedDefault) << testCase.LabelText;
        EXPECT_FLOAT_EQ(field->GetValue(), testCase.ExpectedDefault) << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, testCase.PropertyKey), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, testCase.PropertyKey), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_EQ(m_History.GetUndoCount(), undoCountBefore + 1u) << testCase.LabelText;

        Settle();
    }

    // Undo and redo round-trip the last reset cleanly (Hex Rotation: 0.25 <-> 1.0).
    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "hexRotation"), 0.25f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "hexRotation"), 0.25f);
    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "hexRotation"), 1.0f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "hexRotation"), 1.0f);

    // Edit Roughness to another non-default value, rebuild inspector (changing initial), and confirm
    // double-click still resets to the canonical default 0.5 rather than the rebuilt initial 0.2.
    UIElement* roughnessRow = ::EditorTesting::FindLabelRow(*m_Root, "Roughness");
    ASSERT_NE(roughnessRow, nullptr);
    auto* roughnessField = ::EditorTesting::FindFirst<FloatField>(*roughnessRow);
    ASSERT_NE(roughnessField, nullptr);
    TypeAndCommit(*roughnessField, "0.2");
    m_History.CommitPendingEdit();
    ASSERT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "roughness"), 0.2f);

    Settle();
    Label* rebuiltLabel = ::EditorTesting::FindLabel(*m_Root, "Roughness");
    UIElement* rebuiltRow = ::EditorTesting::FindLabelRow(*m_Root, "Roughness");
    ASSERT_NE(rebuiltLabel, nullptr);
    ASSERT_NE(rebuiltRow, nullptr);
    auto* rebuiltSlider = ::EditorTesting::FindFirst<Slider>(*rebuiltRow);
    auto* rebuiltField = ::EditorTesting::FindFirst<FloatField>(*rebuiltRow);
    ASSERT_NE(rebuiltSlider, nullptr);
    ASSERT_NE(rebuiltField, nullptr);
    ASSERT_FLOAT_EQ(rebuiltSlider->GetValue(), 0.2f);

    DoubleClickLabel(*rebuiltLabel);
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(rebuiltSlider->GetValue(), 0.5f);
    EXPECT_FLOAT_EQ(rebuiltField->GetValue(), 0.5f);
    EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "roughness"), 0.5f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "roughness"), 0.5f);
}

// An Unlit material that authors no exposure weight shows the row at the 0 an unlit particle takes; an edit writes
// the weight, and a reset returns to 0.
TEST_F(MaterialInspectorFloatSliderTests, UnlitMaterialShowsTheExposureWeightRowAtTheUnlitParticleDefault)
{
    ASSERT_NE(LoadAndInspect("UnlitFlame.material", kUnlitMaterialJson), nullptr);
    constexpr const char* kLabel = "Emissive Exposure Weight";
    constexpr const char* kKey = "emissiveExposureWeight";

    const SliderRowControls shown = FindSliderRow(*m_Root, kLabel);
    ASSERT_NE(shown.SliderControl, nullptr) << "the Unlit material has no exposure weight row";
    ASSERT_NE(shown.FieldControl, nullptr);
    EXPECT_FLOAT_EQ(shown.SliderControl->GetValue(), 0.0f);

    TypeAndCommit(*shown.FieldControl, "0.5");
    m_History.CommitPendingEdit();
    Settle();
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, kKey), 0.5f);

    const SliderRowControls edited = FindSliderRow(*m_Root, kLabel);
    ASSERT_NE(edited.RowLabel, nullptr);
    ASSERT_FLOAT_EQ(edited.SliderControl->GetValue(), 0.5f);
    DoubleClickLabel(*edited.RowLabel);
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, kKey), 0.0f);
}

TEST_F(MaterialInspectorFloatSliderTests, DeclaredRangedFloatLabelDoubleClickResetsToClampedDeclaredDefault)
{
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect(
        "DeclaredFloatSliders.material", kDeclaredFloatMaterialJson, "declared_float.glsl",
        kDeclaredFloatSurfaceShader);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);

    struct DeclaredResetCase
    {
        const char* LabelText;
        const char* PropertyKey;
        float InitialValue;
        float ExpectedDefault;
    };
    const DeclaredResetCase cases[] = {
        {"Density", "density", 0.85f, 0.35f},
        {"Shifted", "shifted", 5.0f, 2.0f},
        {"High Default", "highDefault", 2.5f, 4.0f},
    };

    for (const DeclaredResetCase& testCase : cases)
    {
        const Rendering::ShaderProperty* prop = table->Find(testCase.PropertyKey);
        ASSERT_NE(prop, nullptr) << testCase.PropertyKey;

        Label* label = ::EditorTesting::FindLabel(*m_Root, testCase.LabelText);
        UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, testCase.LabelText);
        ASSERT_NE(label, nullptr) << testCase.LabelText;
        ASSERT_NE(row, nullptr) << testCase.LabelText;
        auto* slider = ::EditorTesting::FindFirst<Slider>(*row);
        auto* field = ::EditorTesting::FindFirst<FloatField>(*row);
        ASSERT_NE(slider, nullptr) << testCase.LabelText;
        ASSERT_NE(field, nullptr) << testCase.LabelText;
        ASSERT_FLOAT_EQ(slider->GetValue(), testCase.InitialValue) << testCase.LabelText;
        ASSERT_FLOAT_EQ(field->GetValue(), testCase.InitialValue) << testCase.LabelText;

        const std::size_t undoCountBefore = m_History.GetUndoCount();
        DoubleClickLabel(*label);
        m_History.CommitPendingEdit();

        EXPECT_FLOAT_EQ(slider->GetValue(), testCase.ExpectedDefault) << testCase.LabelText;
        EXPECT_FLOAT_EQ(field->GetValue(), testCase.ExpectedDefault) << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, testCase.PropertyKey), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, testCase.PropertyKey), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), prop->ByteOffset), testCase.ExpectedDefault)
            << testCase.LabelText;
        EXPECT_EQ(m_History.GetUndoCount(), undoCountBefore + 1u) << testCase.LabelText;

        Settle();
    }

    // Undo and redo round-trip the last reset cleanly (High Default: 2.5 <-> 4.0).
    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "highDefault"), 2.5f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "highDefault"), 2.5f);
    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "highDefault"), 4.0f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "highDefault"), 4.0f);
}

TEST_F(MaterialInspectorFloatSliderTests, BuiltInRangedFloatCancelRestoresControlsAndRuntimeWithoutSavingOrRecordingUndo)
{
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("BuiltInCancel.material", kBuiltInCancelMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);

    VerifyAllCancelPathsOnRow("Roughness", "roughness", 0.85f, LegacyLaneOffset("roughness"), "0.2", 0.2f);

    // An omitted default property (alphaCutoff on Mask) cancelled during drag must remain absent
    // from the file on disk and add no undo step.
    const std::string bytesBefore = ReadFileBytes(m_MaterialPath);
    ASSERT_FALSE(nlohmann::json::parse(bytesBefore).at("properties").contains("alphaCutoff"));

    Label* cutoffLabel = ::EditorTesting::FindLabel(*m_Root, "Alpha Cutoff");
    UIElement* cutoffRow = ::EditorTesting::FindLabelRow(*m_Root, "Alpha Cutoff");
    ASSERT_NE(cutoffLabel, nullptr);
    ASSERT_NE(cutoffRow, nullptr);
    auto* cutoffSlider = ::EditorTesting::FindFirst<Slider>(*cutoffRow);
    auto* cutoffField = ::EditorTesting::FindFirst<FloatField>(*cutoffRow);
    ASSERT_NE(cutoffSlider, nullptr);
    ASSERT_NE(cutoffField, nullptr);
    ASSERT_FLOAT_EQ(cutoffSlider->GetValue(), kDefaultAlphaCutoff);

    m_Ui->OnMouseButton(0, true);
    ::EditorTesting::SendLabelMouse(*cutoffLabel, kEventMouseDown, 0.0f);
    ::EditorTesting::SendLabelMouse(*cutoffLabel, kEventMouseMove, kLabelDragDeltaLeftPx);
    EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
    ASSERT_NE(cutoffSlider->GetValue(), kDefaultAlphaCutoff);

    {
        const FileSystem::NoFileIoScope noFileIo;
        ::EditorTesting::SendLabelMouse(*cutoffLabel, kEventMouseCancel, kLabelDragDeltaLeftPx);
        m_Ui->OnMouseButton(0, false);
        Settle();
    }

    EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    UIElement* cutoffRowAfter = ::EditorTesting::FindLabelRow(*m_Root, "Alpha Cutoff");
    ASSERT_NE(cutoffRowAfter, nullptr);
    auto* cutoffSliderAfter = ::EditorTesting::FindFirst<Slider>(*cutoffRowAfter);
    auto* cutoffFieldAfter = ::EditorTesting::FindFirst<FloatField>(*cutoffRowAfter);
    ASSERT_NE(cutoffSliderAfter, nullptr);
    ASSERT_NE(cutoffFieldAfter, nullptr);
    EXPECT_FLOAT_EQ(cutoffSliderAfter->GetValue(), kDefaultAlphaCutoff);
    EXPECT_FLOAT_EQ(cutoffFieldAfter->GetValue(), kDefaultAlphaCutoff);
    EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), LegacyLaneOffset("alphaCutoff")), kDefaultAlphaCutoff);
    EXPECT_EQ(ReadFileBytes(m_MaterialPath), bytesBefore);
    EXPECT_FALSE(nlohmann::json::parse(ReadFileBytes(m_MaterialPath)).at("properties").contains("alphaCutoff"));

    VerifyPostCancelCommitUndoRedo("Roughness", "roughness", 0.85f, LegacyLaneOffset("roughness"), "0.4", 0.4f);
}

TEST_F(MaterialInspectorFloatSliderTests,
       DeclaredRangedFloatCancelRestoresControlsAndRuntimeWithoutSavingOrRecordingUndo)
{
    Engine::Renderer::Material* runtimeMaterial = LoadAndInspect(
        "DeclaredFloatCancel.material", kDeclaredFloatMaterialJson, "declared_float.glsl",
        kDeclaredFloatSurfaceShader);
    ASSERT_NE(runtimeMaterial, nullptr);
    const Rendering::ShaderPropertyTable* table = runtimeMaterial->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    const Rendering::ShaderProperty* densityProp = table->Find("density");
    ASSERT_NE(densityProp, nullptr);

    VerifyAllCancelPathsOnRow("Density", "density", 0.85f, densityProp->ByteOffset, "0.2", 0.2f);
    VerifyPostCancelCommitUndoRedo("Density", "density", 0.85f, densityProp->ByteOffset, "0.4", 0.4f);

    // Multi-digit typing where the first digit lies below RangeMin ("1" on the way to "12" in [5, 20]):
    // typing "1" must not overwrite the editor text before "2" arrives, and out-of-range commits clamp.
    UIElement* midRow = ::EditorTesting::FindLabelRow(*m_Root, "Mid Range");
    ASSERT_NE(midRow, nullptr);
    auto* midSlider = ::EditorTesting::FindFirst<Slider>(*midRow);
    auto* midField = ::EditorTesting::FindFirst<FloatField>(*midRow);
    ASSERT_NE(midSlider, nullptr);
    ASSERT_NE(midField, nullptr);

    TypeAndCommit(*midField, "12");
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(midField->GetValue(), 12.0f);
    EXPECT_EQ(EditorText(*midField), "12");
    EXPECT_FLOAT_EQ(midSlider->GetValue(), 12.0f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "midRange"), 12.0f);

    TypeAndCommit(*midField, "50");
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(midField->GetValue(), 20.0f);
    EXPECT_FLOAT_EQ(midSlider->GetValue(), 20.0f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "midRange"), 20.0f);

    TypeAndCommit(*midField, "0");
    m_History.CommitPendingEdit();
    EXPECT_FLOAT_EQ(midField->GetValue(), 5.0f);
    EXPECT_FLOAT_EQ(midSlider->GetValue(), 5.0f);
    EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "midRange"), 5.0f);
}

TEST_F(MaterialInspectorFloatSliderTests, OutOfRangeAuthoredValuePreservedOnDisplayAndEscapeCancel)
{
    constexpr const char* kOutOfRangeMaterialJson = R"({
  "schemaVersion": 3,
  "materialName": "OutOfRangeRefraction",
  "lightingModel": "StandardPBR",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "properties": {
    "baseColor": [0.8, 0.8, 0.8, 1.0],
    "enableTransmission": true,
    "enableTransmissionThick": true,
    "refractionDistance": 10.0
  },
  "textures": {}
}
)";
    Engine::Renderer::Material* runtimeMaterial =
        LoadAndInspect("OutOfRangeRefraction.material", kOutOfRangeMaterialJson);
    ASSERT_NE(runtimeMaterial, nullptr);

    const uint32_t laneOffset = LegacyLaneOffset("refractionDistance");
    const std::string initialBytes = ReadFileBytes(m_MaterialPath);

    auto assertRestored = [&](bool checkWatchedClass) {
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        EXPECT_EQ(m_History.GetUndoCount(), 0u);
        const SliderRowControls after = FindSliderRow(*m_Root, "Refraction Distance");
        ASSERT_NE(after.SliderControl, nullptr);
        ASSERT_NE(after.FieldControl, nullptr);
        if (checkWatchedClass)
            EXPECT_TRUE(after.SliderControl->HasClass(kWatchedClass));
        EXPECT_FLOAT_EQ(after.SliderControl->GetValue(), 5.0f);
        EXPECT_FLOAT_EQ(after.FieldControl->GetValue(), 10.0f);
        EXPECT_EQ(EditorText(*after.FieldControl), "10");
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), 10.0f);
        EXPECT_FLOAT_EQ(ReadDocumentFloatProperty(*m_Material, "refractionDistance"), 10.0f);
        EXPECT_FLOAT_EQ(ReadSavedFloatProperty(m_MaterialPath, "refractionDistance"), 10.0f);
        EXPECT_EQ(ReadFileBytes(m_MaterialPath), initialBytes);
    };

    const SliderRowControls initial = FindSliderRow(*m_Root, "Refraction Distance");
    ASSERT_NE(initial.RowLabel, nullptr);
    ASSERT_NE(initial.SliderControl, nullptr);
    ASSERT_NE(initial.FieldControl, nullptr);
    EXPECT_FLOAT_EQ(initial.SliderControl->GetMin(), 0.0f);
    EXPECT_FLOAT_EQ(initial.SliderControl->GetMax(), 5.0f);
    assertRestored(false);

    // 1. Label drag + Escape restores 10.0 in the number box and runtime lane without touching disk.
    {
        const SliderRowControls controls = FindSliderRow(*m_Root, "Refraction Distance");
        ASSERT_NE(controls.RowLabel, nullptr);
        ASSERT_NE(controls.SliderControl, nullptr);
        ASSERT_NE(controls.FieldControl, nullptr);

        m_Ui->OnMouseButton(0, true);
        ::EditorTesting::SendLabelMouse(*controls.RowLabel, kEventMouseDown, 0.0f);
        ::EditorTesting::SendLabelMouse(*controls.RowLabel, kEventMouseMove, kLabelDragDeltaLeftPx);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        const float previewed = controls.SliderControl->GetValue();
        ASSERT_LT(previewed, 5.0f);
        EXPECT_FLOAT_EQ(controls.FieldControl->GetValue(), previewed);
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), previewed);

        controls.SliderControl->AddClass(kWatchedClass);
        {
            const ErrorLineCounter saveErrors("Material:");
            {
                const ScopedMaterialFileReadQueue noReads(nullptr);
                const FileSystem::NoFileIoScope noFileIo;
                ::EditorTesting::SendLabelMouse(*controls.RowLabel, kEventMouseCancel, kLabelDragDeltaLeftPx);
                m_Ui->OnMouseButton(0, false);
                Settle();
            }
            EXPECT_EQ(saveErrors.Lines(), 0);
        }
        assertRestored(true);
        FindSliderRow(*m_Root, "Refraction Distance").SliderControl->RemoveClass(kWatchedClass);
    }

    // 2. Slider track drag + Escape restores 10.0 in the number box and runtime lane without touching disk.
    {
        const SliderRowControls controls = FindSliderRow(*m_Root, "Refraction Distance");
        ASSERT_NE(controls.SliderControl, nullptr);
        ASSERT_NE(controls.FieldControl, nullptr);

        UILayoutAccess::SetLastLayoutRect(*controls.SliderControl, 0.0f, 0.0f, 200.0f, 24.0f);
        SendSliderPress(*controls.SliderControl, 40.0f);
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        const float previewed = controls.SliderControl->GetValue();
        ASSERT_LT(previewed, 5.0f);
        EXPECT_FLOAT_EQ(controls.FieldControl->GetValue(), previewed);
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), previewed);

        controls.SliderControl->AddClass(kWatchedClass);
        {
            const ErrorLineCounter saveErrors("Material:");
            {
                const ScopedMaterialFileReadQueue noReads(nullptr);
                const FileSystem::NoFileIoScope noFileIo;
                SendSliderCancel(*controls.SliderControl);
                Settle();
            }
            EXPECT_EQ(saveErrors.Lines(), 0);
        }
        assertRestored(true);
        FindSliderRow(*m_Root, "Refraction Distance").SliderControl->RemoveClass(kWatchedClass);
    }

    // 3. FloatField typing + Escape restores 10.0 in the number box and runtime lane without touching disk.
    {
        const SliderRowControls controls = FindSliderRow(*m_Root, "Refraction Distance");
        ASSERT_NE(controls.SliderControl, nullptr);
        ASSERT_NE(controls.FieldControl, nullptr);

        controls.FieldControl->OnFocusChanged(true);
        controls.FieldControl->SelectAll();
        controls.FieldControl->OnChar(static_cast<unsigned char>('2'));
        EXPECT_FALSE(m_History.HasOpenInteractiveEdit());
        EXPECT_FLOAT_EQ(controls.SliderControl->GetValue(), 2.0f);
        EXPECT_FLOAT_EQ(ReadFloatLane(*FindRuntimeMaterial(), laneOffset), 2.0f);

        controls.SliderControl->AddClass(kWatchedClass);
        {
            const ErrorLineCounter saveErrors("Material:");
            {
                const ScopedMaterialFileReadQueue noReads(nullptr);
                const FileSystem::NoFileIoScope noFileIo;
                controls.FieldControl->OnKey(Input::kKeyCode_Escape, 0, nullptr);
                controls.FieldControl->OnFocusChanged(false);
                Settle();
            }
            EXPECT_EQ(saveErrors.Lines(), 0);
        }
        assertRestored(true);
        FindSliderRow(*m_Root, "Refraction Distance").SliderControl->RemoveClass(kWatchedClass);
    }
}

} // namespace FloatSliderTest
} // namespace
