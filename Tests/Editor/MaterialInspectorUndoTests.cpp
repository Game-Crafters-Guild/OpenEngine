// Each row of the Material Inspector: an edit is one undo step, Undo gives the file back byte for byte, and the
// inspector that is built again after the edit still records the next one. The test finds the rows in the built
// inspector, so a new row is in it without a list, and a row with a control that the test cannot change fails.
#include "Assets/MaterialAsset.h"
#include "Editor/DragDropPayloads.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/SharedFileRead.h"
#include "Inspectors/MaterialInspector.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "ScopedRenderingLoop.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
// Every optional part of the built-in surface is on, so that its rows are in the inspector.
constexpr const char* kBuiltInMaterial = R"({
  "schemaVersion": 3,
  "materialName": "Paint",
  "lightingModel": "StandardPBR",
  "properties": {
    "baseColor": [0.8, 0.9, 1.0, 1.0], "roughness": 0.5, "metallic": 0.1, "specularIor": 1.45, "opacity": 1.0,
    "emissive": [1.0, 0.5, 0.25], "emissionLuminance": 100.0, "enableClearCoat": true, "clearCoat": 0.5,
    "clearCoatRoughness": 0.2, "enableSheen": true, "enableFuzz": true, "enableAnisotropy": true, "anisotropy": 0.3,
    "enableSubsurface": true, "enableTransmission": true, "enableIridescence": true, "iridescence": 0.4,
    "hexTiling": true, "customFloat": 1.5, "customInt": 3, "customFlag": true, "customVector": [1.0, 2.0, 3.0],
    "customList": [1.0, 2.0, 3.0, 4.0, 5.0]
  },
  "textures": {}
}
)";

// A surface shader that declares one property of each type.
constexpr const char* kDeclaringShader = R"(// @property float amount "Amount" default=0.5
// @property float bounded "Bounded" default=0.5 range=0,1
// @property int steps "Steps" default=4
// @property int boundedSteps "Bounded Steps" default=4 range=1,8
// @property bool active "Active" default=1
// @property enum axis "Axis" values=UV,WorldY,Radial default=UV
// @property vec2 offset "Offset" default=0,0
// @property vec4 weights "Weights" default=0,0,0,0
// @property color tone "Tone" default=1,1,1
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
    return o;
}
)";
constexpr const char* kDeclaringMaterial = R"({
  "schemaVersion": 3,
  "materialName": "Declared",
  "lightingModel": "StandardPBR",
  "surfaceShader": "declared.glsl",
  "properties": {},
  "textures": {}
}
)";

// Changes the value of `element` as a person does, when it is a control with a value: an asset field gets the one of
// `files` that it takes. False for every other element.
bool ChangeValue(UIElement& element, const std::optional<ColorPickerCallbacks>& picker,
                 const std::vector<std::filesystem::path>& files)
{
    if (auto* field = dynamic_cast<FloatField*>(&element))
    {
        // Down from 1, which is the upper limit of many rows.
        field->SetValueWithoutNotify(field->GetValue() + (field->GetValue() < 1.0f ? 0.125f : -0.125f));
        field->NotifyValueChanging();
        field->NotifyValueChanged();
        return true;
    }
    if (auto* field = dynamic_cast<IntField*>(&element))
    {
        field->SetValueWithoutNotify(field->GetValue() + 1);
        field->NotifyValueChanging();
        field->NotifyValueChanged();
        return true;
    }
    if (auto* field = dynamic_cast<Vector3Field*>(&element))
    {
        const auto value = field->GetValue();
        field->SetValue({value.x + 1.0f, value.y, value.z});
        return true;
    }
    if (auto* toggle = dynamic_cast<Toggle*>(&element))
    {
        toggle->SetValue(!toggle->GetValue());
        return true;
    }
    if (auto* dropdown = dynamic_cast<Dropdown*>(&element))
    {
        const int index = dropdown->GetSelectedIndex();
        dropdown->SetSelectedIndex(index == 0 ? 1 : 0);
        return true;
    }
    if (auto* field = dynamic_cast<TextField*>(&element))
    {
        // A list of numbers: one more digit in the last one.
        field->SetValueWithoutNotify(field->GetValue() + "5");
        field->NotifyValueChanged();
        return true;
    }
    // The text beside a color swatch opens the color window.
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText().starts_with('('))
    {
        UIEvent press{};
        press.Id = kEventMouseDown;
        label->DispatchEvent(press);
        if (!picker)
            return false;
        picker->onApply(0xFF336699u, 1.0f);
        return true;
    }
    if (auto* target = dynamic_cast<UI::Interaction::IDropTarget*>(&element))
        for (const std::filesystem::path& file : files)
        {
            UI::Interaction::DropRequest drop{};
            drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{file}, {}, false});
            if (!target->CanDrop(drop).Allowed)
                continue;
            target->PerformDrop(drop);
            return true;
        }
    return false;
}

// The element that holds the control of a row (InspectorUI::AddFieldContainer).
bool IsField(const UIElement& element)
{
    return element.HasClass("inspector-field");
}

// The text of the row that holds `element`: the first label before it, so no label of the control itself.
std::string RowName(UIElement& element)
{
    for (UIElement* child = &element; UIElement* parent = child->GetParent(); child = parent)
        for (const auto& sibling : parent->GetChildren())
        {
            if (sibling.get() == child)
                break;
            if (const Label* label = ::EditorTesting::FindFirst<Label>(*sibling); label && !label->GetText().empty())
                return label->GetText();
        }
    return "?";
}

// A material on disk with its inspector, built new for each row that the test edits.
class InspectedMaterial
{
  public:
    explicit InspectedMaterial(const std::filesystem::path& file) : m_Material(GUID::Generate(), file)
    {
        EXPECT_TRUE(m_Material.Load());
        auto host = std::make_unique<UIElement>();
        m_Root = host.get();
        m_Ui.SetRoot(std::move(host));
        BuildMaterialInspectorUI(
            m_Root, &m_Material,
            [this](std::uint32_t, float, ColorPickerCallbacks callbacks) { m_Picker = std::move(callbacks); }, {},
            &m_History);
    }

    std::vector<UIElement*> Elements()
    {
        std::vector<UIElement*> found;
        ::EditorTesting::CollectAll<UIElement>(*m_Root, found);
        return found;
    }

    bool Change(UIElement& element, const std::vector<std::filesystem::path>& files = {})
    {
        // Inside an event dispatch, as a click or a key does it.
        UIElement::SetInEventDispatch(true);
        const bool changed = ChangeValue(element, m_Picker, files);
        UIElement::SetInEventDispatch(false);
        m_Ui.GetDispatcher()->Drain();
        return changed;
    }

    // The toggle that every material has.
    Toggle* DoubleSided()
    {
        UIElement* row = ::EditorTesting::FindLabelRow(*m_Root, "Double Sided");
        return row ? ::EditorTesting::FindFirst<Toggle>(*row) : nullptr;
    }

    Editor::UndoRedoService& History() { return m_History; }

  private:
    MaterialAsset m_Material;
    Editor::UndoRedoService m_History;
    std::optional<ColorPickerCallbacks> m_Picker;
    UIManager m_Ui{nullptr};
    UIElement* m_Root = nullptr;
};

class MaterialInspectorUndoTests : public GameEngine::EditorTesting::SharedEditorEngineTest
{
  protected:
    static std::string ReadFile(const std::filesystem::path& file)
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(file, text));
        return std::string(text);
    }

    // Edits each control of the inspector of a file with `text` alone. Returns the rows that changed the file.
    std::vector<std::string> EditEachRow(const std::filesystem::path& file, const std::string& text)
    {
        std::vector<std::filesystem::path> assets;
        for (const char* name : {"Dropped.png", "Dropped.glsl", "Dropped.graph"})
        {
            assets.push_back(m_Folder.Path() / name);
            std::ofstream(assets.back(), std::ios::binary) << "{}";
        }
        std::ofstream(file, std::ios::binary) << text;
        const std::size_t count = InspectedMaterial(file).Elements().size();
        std::vector<std::string> rows;
        std::set<std::size_t> edited; // the places of the fields in Elements()
        for (std::size_t i = 0; i < count; ++i)
        {
            std::ofstream(file, std::ios::binary) << text;
            InspectedMaterial shown(file);
            const std::vector<UIElement*> elements = shown.Elements();
            UIElement* element = elements.at(i);
            const std::string row = RowName(*element);
            const UIElement* field = element;
            while (field && !IsField(*field))
                field = field->GetParent();
            const auto place = static_cast<std::size_t>(std::ranges::find(elements, field) - elements.begin());
            if (!shown.Change(*element, assets) || ReadFile(file) == text)
                continue;
            rows.push_back(row);
            edited.insert(place);
            EXPECT_EQ(shown.History().GetUndoCount(), 1u) << row << ": the edit is no undo step";
            Toggle* next = shown.DoubleSided();
            if (!next)
            {
                ADD_FAILURE() << row << ": the inspector was not built again";
                continue;
            }
            const std::size_t steps = shown.History().GetUndoCount();
            shown.Change(*next);
            EXPECT_EQ(shown.History().GetUndoCount(), steps + 1) << row << ": the edit after it is no undo step";
            while (shown.History().CanUndo())
                shown.History().Undo();
            EXPECT_EQ(ReadFile(file), text) << row << ": Undo did not give the file back";
        }
        std::ofstream(file, std::ios::binary) << text;
        InspectedMaterial shown(file);
        const std::vector<UIElement*> elements = shown.Elements();
        for (std::size_t i = 0; i < elements.size(); ++i)
            EXPECT_TRUE(!IsField(*elements[i]) || edited.contains(i))
                << RowName(*elements[i]) << ": the test cannot change the control of this row; add it to ChangeValue";
        return rows;
    }

    TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_material_inspector_undo")};
};

// The rows of a shader's own properties need the render services, which read the shader.
class MaterialInspectorDeclaredUndoTests : public MaterialInspectorUndoTests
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
        context.CacheRoot = m_Folder.Path() / "ShaderCache";
        context.IncludeDirs = {shaders};
        m_RenderServices.Materials().SetMaterialBuildContext(context);
    }

    void TearDown() override
    {
        m_RenderingLoop.reset();
        if (m_Device)
            m_RenderServices.Shutdown();
    }

    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_RenderServices;
    std::optional<GameEngine::EditorTesting::ScopedRenderingLoop> m_RenderingLoop;
};
} // namespace

TEST_F(MaterialInspectorUndoTests, EachRowOfTheBuiltInSurfaceIsAnUndoStep)
{
    const std::vector<std::string> rows = EditEachRow(m_Folder.Path() / "Paint.material", kBuiltInMaterial);
    EXPECT_GT(rows.size(), 30u) << "control: the rows were not found";
}

TEST_F(MaterialInspectorDeclaredUndoTests, EachRowOfADeclaredPropertyIsAnUndoStep)
{
    std::ofstream(m_Folder.Path() / "declared.glsl", std::ios::binary) << kDeclaringShader;
    const std::vector<std::string> rows = EditEachRow(m_Folder.Path() / "Declared.material", kDeclaringMaterial);
    for (const char* name :
         {"Amount", "Bounded", "Steps", "Bounded Steps", "Active", "Axis", "Offset", "Weights", "Tone"})
        EXPECT_NE(std::ranges::find(rows, name), rows.end()) << "control: no edit of the row " << name;
}
