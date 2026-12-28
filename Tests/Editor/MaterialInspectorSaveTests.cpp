#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Editor/DragDropPayloads.h"
#include "Editor/Materials/MaterialFile.h"
#include "Editor/Materials/MaterialFileReadQueueForTests.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"
#include "Inspectors/MaterialInspector.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/ShaderGraph/SgTypes.h"
#include "ScopedFileRangeHold.h"
#include "ScopedNewFilesDenied.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/AssetField.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UIElementSearch.h"
#include "UndoRedo/History/HistoryValueFormatter.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
constexpr const char* kAlbedoGuid = "3f2a8c1e-5b7d-4e9a-8c6f-1d2e3f4a5b6c";
constexpr const char* kRoughnessWrittenTwice = "the key \"roughness\" is written twice in \"properties\"";

// An imported MaterialX surface: the inspector shows it shader-locked, with Convert to .material.
constexpr const char* kMaterialXFile = R"(<?xml version="1.0"?>
<materialx version="1.39">
  <open_pbr_surface name="M" type="surfaceshader">
    <input name="base_color" type="color3" value="0.8, 0.2, 0.1"/>
  </open_pbr_surface>
</materialx>
)";

// A material file as an author writes it: five properties, four-space indent, arrays on one line
// and fields outside "properties" in the author's order.
constexpr const char* kAuthoredFile = R"({
    "schemaVersion": 3,
    "materialName": "Hand Written",
    "lightingModel": "StandardPBR",
    "doubleSided": true,
    "properties": {
        "baseColor": [0.8, 0.9, 1.0, 1.0],
        "roughness": 0.5,
        "emissive": [1.0, 0.5, 0.25],
        "specularIor": 1.45,
        "enableClearCoat": false
    },
    "textures": {
        "albedoMap": "3f2a8c1e-5b7d-4e9a-8c6f-1d2e3f4a5b6c"
    }
}
)";

constexpr const char* kBlendNoteStart = "Blend has no effect on a mesh";
constexpr const char* kOpaqueBlendNote =
    "Blend has no effect on a mesh while Alpha Mode is Opaque. Set Alpha Mode to Blend to use it. Particles always "
    "use it.";
constexpr const char* kMaskBlendNote =
    "Blend has no effect on a mesh while Alpha Mode is Mask. Set Alpha Mode to Blend to use it. Particles always "
    "use it.";
constexpr const char* kCustomBlendLine =
    "Blend from the file: srcColor = DstColor, dstColor = Zero, colorOp = Add, srcAlpha = One, dstAlpha = "
    "OneMinusSrcAlpha, alphaOp = Add. Edit it in the material file, or pick an option to replace it.";

using EditorTesting::FindFirst;

UIElement* FindRow(UIElement& root, const std::string& labelText)
{
    if (auto* label = dynamic_cast<Label*>(&root); label && label->GetText() == labelText)
    {
        auto* parent = label->GetParent();
        return parent->HasClass("inspector-label-cell") ? parent->GetParent() : parent;
    }
    for (const auto& child : root.GetChildren())
        if (auto* row = FindRow(*child, labelText))
            return row;
    return nullptr;
}

// The row whose label cell reads `labelText`. A dropdown header with the same text does not count.
UIElement* FindLabeledRow(UIElement& root, const std::string& labelText)
{
    if (auto* label = dynamic_cast<Label*>(&root);
        label && label->HasClass("inspector-label") && label->GetText() == labelText)
        return label->GetParent()->GetParent();
    for (const auto& child : root.GetChildren())
        if (auto* row = FindLabeledRow(*child, labelText))
            return row;
    return nullptr;
}

// The text beside the swatch of the color row `label`. A press on it opens the picker.
Label* FindColorText(UIElement& root, const std::string& label)
{
    UIElement* row = FindLabeledRow(root, label);
    UIElement* field = row && row->GetChildren().size() > 1 ? row->GetChildren()[1].get() : nullptr;
    return field ? FindFirst<Label>(*field) : nullptr;
}

void PressColorText(UIElement& root, const std::string& label)
{
    Label* text = FindColorText(root, label);
    ASSERT_NE(text, nullptr);
    UIEvent press{};
    press.Id = kEventMouseDown;
    text->DispatchEvent(press);
}

// 0xFF336699 as the material file holds it.
void ExpectPickedBaseColor(const std::string& file)
{
    const nlohmann::json saved = nlohmann::json::parse(file).at("properties").at("baseColor");
    ASSERT_EQ(saved.size(), 4u);
    EXPECT_NEAR(saved[0].get<float>(), 0.2f, 0.001f);
    EXPECT_NEAR(saved[1].get<float>(), 0.4f, 0.001f);
    EXPECT_NEAR(saved[2].get<float>(), 0.6f, 0.001f);
}

AssetField* FindAssetField(UIElement& root, const GUID& value)
{
    if (auto* field = dynamic_cast<AssetField*>(&root); field && field->GetValue() == value)
        return field;
    for (const auto& child : root.GetChildren())
        if (auto* field = FindAssetField(*child, value))
            return field;
    return nullptr;
}

// The asset field that shows the albedo map `text`, or null.
AssetField* FindFieldShowing(UIElement& root, const std::string& text)
{
    if (auto* field = dynamic_cast<AssetField*>(&root); field && EditorTesting::FindLabel(*field, text))
        return field;
    for (const auto& child : root.GetChildren())
        if (auto* field = FindFieldShowing(*child, text))
            return field;
    return nullptr;
}

// The first button under `root`, depth first, whose text is `text`.
Button* FindButton(UIElement& root, const std::string& text)
{
    if (auto* button = dynamic_cast<Button*>(&root); button && button->GetText() == text)
        return button;
    for (const auto& child : root.GetChildren())
        if (auto* found = FindButton(*child, text))
            return found;
    return nullptr;
}

void SendClick(Button& button)
{
    UIEvent event{};
    event.Id = kEventButtonClick;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

std::string Replaced(std::string text, const std::string& from, const std::string& to)
{
    const std::size_t at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos)
        text.replace(at, from.size(), to);
    return text;
}

// Counts the lines of `level` (by default errors) that hold `needle`. The logger owns the sink; only the callback
// is unregistered.
class ErrorLineCounter
{
  public:
    explicit ErrorLineCounter(std::string needle, Logger::LogLevel level = Logger::LogLevel::Error)
        : m_Needle(std::move(needle)), m_Level(level)
    {
        Logger::Log::Initialize({Logger::LogLevel::Debug, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback([this](const Logger::LogMessage& message) { Count(message); });
    }
    ~ErrorLineCounter() { m_Sink->UnregisterCallback(m_CallbackId); }

    int Lines() const
    {
        Logger::Log::Flush();
        return m_Count.load();
    }

  private:
    void Count(const Logger::LogMessage& message)
    {
        if (message.Level == m_Level && message.Message.find(m_Needle) != std::string::npos)
            ++m_Count;
    }

    std::string m_Needle;
    Logger::LogLevel m_Level = Logger::LogLevel::Error;
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    std::atomic<int> m_Count{0};
};
} // namespace

class MaterialInspectorSaveTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        auto& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_Path = std::filesystem::temp_directory_path() / (GUID::Generate().ToString() + ".material");
        WriteFile(kAuthoredFile);
        m_Material = std::make_unique<MaterialAsset>(GUID::Generate(), m_Path);
        ASSERT_TRUE(m_Material->Load());
        Build();
    }

    void TearDown() override
    {
        m_Root.RemoveAllChildren();
        m_History.Clear();
        for (const GUID& guid : m_Registered)
            EngineCore::GetInstance().GetAssetManager().GetRegistry().UnregisterAsset(guid);
        m_Material.reset();
        std::error_code error;
        std::filesystem::permissions(
            m_Path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::add, error);
        std::filesystem::remove(m_Path, error);
    }

    void Build()
    {
        m_Root.RemoveAllChildren();
        BuildMaterialInspectorUI(&m_Root, m_Material.get(), {}, {}, &m_History);
    }

    // The project knows the material file at `path` as the asset `guid`.
    void Register(const std::filesystem::path& path, const GUID& guid)
    {
        AssetMetadata metadata{};
        metadata.Guid = guid;
        metadata.Type = AssetType::Material;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Path = path;
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(metadata));
        m_Registered.push_back(guid);
    }

    void WriteFile(const std::string& text) const
    {
        std::ofstream output(m_Path, std::ios::binary);
        output << text;
    }

    // Replaces the file with `text` and loads it, as a hot reload does after an edit in a text editor.
    void LoadFile(const std::string& text)
    {
        WriteFile(text);
        const AssetManager::ScopedThreadAssetManager loading(&EngineCore::GetInstance().GetAssetManager());
        (void)m_Material->Reload();
        Build();
    }

    std::string ReadFile() const
    {
        std::ifstream input(m_Path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    // Types `value` into the row's number field and commits it, as Enter does.
    void CommitRow(const std::string& label, float value)
    {
        UIElement* row = FindRow(m_Root, label);
        ASSERT_NE(row, nullptr) << label;
        auto* field = FindFirst<FloatField>(*row);
        ASSERT_NE(field, nullptr) << label;
        field->SetValueWithoutNotify(value);
        field->NotifyValueChanging();
        field->NotifyValueChanged();
        m_History.CommitPendingEdit();
    }

    // The inspector notice whose text starts with `start`, or null.
    static UIElement* FindNotice(UIElement& root, const std::string& start)
    {
        if (dynamic_cast<EditorUI::InspectorNotice*>(&root) && HoldsText(root, start))
            return &root;
        for (const auto& child : root.GetChildren())
            if (UIElement* notice = FindNotice(*child, start))
                return notice;
        return nullptr;
    }

    // The position of `child` among its parent's children.
    static std::ptrdiff_t ChildIndex(const UIElement& child)
    {
        const auto& siblings = child.GetParent()->GetChildren();
        const auto found = std::find_if(siblings.begin(), siblings.end(),
                                        [&child](const auto& sibling) { return sibling.get() == &child; });
        return std::distance(siblings.begin(), found);
    }

    static bool HoldsText(UIElement& element, const std::string& start)
    {
        if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText().starts_with(start))
            return true;
        for (const auto& child : element.GetChildren())
            if (HoldsText(*child, start))
                return true;
        return false;
    }

    // The dropdown of the Render State section's Blend row. The row is found by its label cell: the
    // Alpha Mode dropdown also shows the word Blend.
    Dropdown* BlendDropdown()
    {
        UIElement* row = FindLabeledRow(m_Root, "Blend");
        return row ? FindFirst<Dropdown>(*row) : nullptr;
    }

    std::filesystem::path m_Path;
    std::vector<GUID> m_Registered;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
    UIElement m_Root;
};

TEST_F(MaterialInspectorSaveTests, RowEditChangesOnlyTheEditedValue)
{
    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(ReadFile(), Replaced(kAuthoredFile, "\"roughness\": 0.5", "\"roughness\": 0.6"));
    EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.6f);
}

TEST_F(MaterialInspectorSaveTests, EditOfAKeyTheFileDoesNotHoldAddsOnlyThatKey)
{
    CommitRow("Metallic", 0.3f);

    EXPECT_EQ(ReadFile(), Replaced(kAuthoredFile, "\"enableClearCoat\": false\n",
                                   "\"enableClearCoat\": false,\n        \"metallic\": 0.3\n"));
}

TEST_F(MaterialInspectorSaveTests, TextureSlotEditChangesOnlyThatSlot)
{
    AssetField* field = FindAssetField(m_Root, GUID(kAlbedoGuid));
    ASSERT_NE(field, nullptr);
    field->Clear();
    m_History.CommitPendingEdit();

    EXPECT_EQ(ReadFile(), Replaced(kAuthoredFile, std::string("\"albedoMap\": \"") + kAlbedoGuid + "\"",
                                   "\"albedoMap\": null"));
}

TEST_F(MaterialInspectorSaveTests, UndoWritesTheAuthoredBytesBack)
{
    UIElement* row = FindRow(m_Root, "Roughness");
    ASSERT_NE(row, nullptr);
    auto* field = FindFirst<FloatField>(*row);
    ASSERT_NE(field, nullptr);
    field->SetValueWithoutNotify(0.6f);
    field->NotifyValueChanging();
    field->NotifyValueChanged();
    m_History.CommitPendingEdit();
    ASSERT_EQ(m_History.GetUndoCount(), 1u);
    ASSERT_NE(ReadFile(), kAuthoredFile);

    const std::string edited = ReadFile();

    m_History.Undo();
    EXPECT_EQ(ReadFile(), kAuthoredFile);

    m_History.Redo();
    EXPECT_EQ(ReadFile(), edited);
}

TEST_F(MaterialInspectorSaveTests, BlendPickWritesTheBlockAndOneUndoRestoresTheFile)
{
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);
    ASSERT_EQ(blend->GetHeaderLabel()->GetText(), "Alpha");

    blend->SetSelectedValue("Additive");

    ASSERT_EQ(m_History.GetUndoCount(), 1u);
    nlohmann::json written = nlohmann::json::parse(ReadFile());
    EXPECT_EQ(written.at("alphaMode"), "Blend");
    EXPECT_EQ(written.at("blend"), nlohmann::json({{"dstColor", "One"}}));
    written.erase("alphaMode");
    written.erase("blend");
    EXPECT_EQ(written, nlohmann::json::parse(kAuthoredFile));
    const std::string additive = ReadFile();

    m_History.Undo();
    EXPECT_EQ(ReadFile(), kAuthoredFile);

    m_History.Redo();
    EXPECT_EQ(ReadFile(), additive);
}

TEST_F(MaterialInspectorSaveTests, BlockThatMatchesAModeListsNoCustomOption)
{
    const std::string additive =
        Replaced(kAuthoredFile, "\"doubleSided\": true,",
                 "\"doubleSided\": true,\n    \"alphaMode\": \"Blend\",\n    \"blend\": { \"dstColor\": \"One\" },");
    for (const std::string& file : {std::string(kAuthoredFile), additive})
    {
        LoadFile(file);
        Dropdown* blend = BlendDropdown();
        ASSERT_NE(blend, nullptr);
        const std::string shown = blend->GetHeaderLabel()->GetText();

        blend->SetSelectedValue("Custom");

        EXPECT_EQ(blend->GetHeaderLabel()->GetText(), shown) << "the list holds a Custom option";
        EXPECT_EQ(ReadFile(), file);
    }
}

TEST_F(MaterialInspectorSaveTests, CustomBlendShowsItsFactorsAndAnotherEditKeepsItsBlock)
{
    const std::string custom =
        Replaced(kAuthoredFile, "\"doubleSided\": true,",
                 "\"doubleSided\": true,\n    \"alphaMode\": \"Blend\",\n"
                 "    \"blend\": { \"srcColor\": \"DstColor\", \"dstColor\": \"Zero\" },");
    LoadFile(custom);
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);
    EXPECT_EQ(blend->GetHeaderLabel()->GetText(), "Custom");
    EXPECT_NE(FindNotice(m_Root, kCustomBlendLine), nullptr);

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(ReadFile(), Replaced(custom, "\"roughness\": 0.5", "\"roughness\": 0.6"));
}

TEST_F(MaterialInspectorSaveTests, NoteUnderTheBlendRowWhileAlphaModeIsNotBlend)
{
    EXPECT_NE(FindNotice(m_Root, kOpaqueBlendNote), nullptr) << "Opaque";

    LoadFile(Replaced(kAuthoredFile, "\"doubleSided\": true,", "\"doubleSided\": true,\n    \"alphaMode\": \"Mask\","));
    EXPECT_NE(FindNotice(m_Root, kMaskBlendNote), nullptr) << "Mask";

    LoadFile(Replaced(kAuthoredFile, "\"doubleSided\": true,", "\"doubleSided\": true,\n    \"alphaMode\": \"Blend\","));
    EXPECT_EQ(FindNotice(m_Root, kBlendNoteStart), nullptr) << "Blend";

    LoadFile(Replaced(kAuthoredFile, "\"lightingModel\": \"StandardPBR\"", "\"lightingModel\": \"ShadowOnly\""));
    EXPECT_EQ(FindNotice(m_Root, kBlendNoteStart), nullptr) << "Shadow Only draws with Blend";
}

TEST_F(MaterialInspectorSaveTests, CustomBlockOnAnOpaqueMaterialShowsTheCustomNoticeAboveTheNote)
{
    LoadFile(Replaced(kAuthoredFile, "\"doubleSided\": true,",
                      "\"doubleSided\": true,\n    \"blend\": { \"srcColor\": \"DstColor\", \"dstColor\": \"Zero\" },"));
    UIElement* custom = FindNotice(m_Root, kCustomBlendLine);
    UIElement* note = FindNotice(m_Root, kOpaqueBlendNote);
    ASSERT_NE(custom, nullptr);
    ASSERT_NE(note, nullptr);

    ASSERT_EQ(custom->GetParent(), note->GetParent());
    EXPECT_LT(ChildIndex(*custom), ChildIndex(*note));
}

TEST_F(MaterialInspectorSaveTests, MaskWithABlendInTheFileShowsTheBlendAndTheNote)
{
    LoadFile(Replaced(kAuthoredFile, "\"doubleSided\": true,",
                      "\"doubleSided\": true,\n    \"alphaMode\": \"Mask\",\n    \"blend\": { \"dstColor\": \"One\" },"));
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);

    EXPECT_EQ(blend->GetHeaderLabel()->GetText(), "Additive");
    UIElement* alphaModeRow = FindLabeledRow(m_Root, "Alpha Mode");
    ASSERT_NE(alphaModeRow, nullptr);
    Dropdown* alphaMode = FindFirst<Dropdown>(*alphaModeRow);
    ASSERT_NE(alphaMode, nullptr);
    EXPECT_EQ(alphaMode->GetHeaderLabel()->GetText(), "Mask");
    EXPECT_NE(FindNotice(m_Root, kMaskBlendNote), nullptr);
}

TEST_F(MaterialInspectorSaveTests, PickOfTheCheckedOptionOnAnOpaqueMaterialChangesNothing)
{
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);
    ASSERT_EQ(blend->GetHeaderLabel()->GetText(), "Alpha");

    blend->SetSelectedValue("Alpha");

    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

TEST_F(MaterialInspectorSaveTests, StandardPickOverACustomBlendAndItsUndoBringBackTheBlockWhole)
{
    const std::string custom =
        Replaced(kAuthoredFile, "\"doubleSided\": true,",
                 "\"doubleSided\": true,\n    \"alphaMode\": \"Blend\",\n"
                 "    \"blend\": { \"srcColor\": \"DstColor\", \"dstColor\": \"Zero\", \"alphaOp\": \"Max\" },");
    LoadFile(custom);
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);

    blend->SetSelectedValue("Additive");
    ASSERT_EQ(nlohmann::json::parse(ReadFile()).at("blend"), nlohmann::json({{"dstColor", "One"}}));

    m_History.Undo();
    EXPECT_EQ(ReadFile(), custom);
}

TEST_F(MaterialInspectorSaveTests, AlphaPickRemovesTheBlock)
{
    LoadFile(Replaced(kAuthoredFile, "\"doubleSided\": true,",
                      "\"doubleSided\": true,\n    \"alphaMode\": \"Blend\",\n    \"blend\": { \"dstColor\": \"One\" },"));
    Dropdown* blend = BlendDropdown();
    ASSERT_NE(blend, nullptr);
    ASSERT_EQ(blend->GetHeaderLabel()->GetText(), "Additive");

    blend->SetSelectedValue("Alpha");

    const nlohmann::json written = nlohmann::json::parse(ReadFile());
    EXPECT_FALSE(written.contains("blend"));
    EXPECT_EQ(written.at("alphaMode"), "Blend");
}

TEST_F(MaterialInspectorSaveTests, RemovedValueStaysOutAfterAnotherEdit)
{
    // The authored file does not hold transmissionWeight; the load fills it in memory only.
    ASSERT_TRUE(m_Material->GetDocument().properties.contains("transmissionWeight"));

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(ReadFile().find("transmissionWeight"), std::string::npos);
}

TEST_F(MaterialInspectorSaveTests, KeyWrittenTwiceIsNotEditedInPlace)
{
    // The load reads the last copy of a key written twice; an edit of the first copy would be lost.
    const std::string twice =
        Replaced(kAuthoredFile, "\"roughness\": 0.5,", "\"roughness\": 0.5,\n        \"roughness\": 0.9,");
    LoadFile(twice);
    const ErrorLineCounter errors(kRoughnessWrittenTwice);

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), twice);
}

TEST_F(MaterialInspectorSaveTests, EraseInAnObjectWithAKeyWrittenTwiceNamesTheKey)
{
    const std::string twice =
        Replaced(kAuthoredFile, "\"roughness\": 0.5,", "\"roughness\": 0.5,\n        \"roughness\": 0.9,");
    LoadFile(twice);
    const ErrorLineCounter errors(kRoughnessWrittenTwice);
    MaterialDocument edited = m_Material->GetDocument();
    edited.properties.erase("emissive");

    EXPECT_FALSE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), twice);
}

TEST_F(MaterialInspectorSaveTests, ChangeOnDiskBeforeTheReloadStays)
{
    // The author changes specularIor in a text editor, and the editor has not loaded the file again yet.
    const std::string newer = Replaced(kAuthoredFile, "\"specularIor\": 1.45", "\"specularIor\": 1.6");
    WriteFile(newer);
    const ErrorLineCounter errors(m_Path.filename().string());

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(errors.Lines(), 0);
    EXPECT_EQ(ReadFile(), Replaced(newer, "\"roughness\": 0.5", "\"roughness\": 0.25"));
}

// The save of a material graph writes its value into the text that the file has now, not into the one that is loaded.
TEST_F(MaterialInspectorSaveTests, AGraphSaveKeepsAChangeOfTheMaterialFileThatIsNotLoaded)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_material_graph_save")};
    const std::filesystem::path graph = folder.Path() / "Surface.graph";
    std::ofstream(graph, std::ios::binary) << "{}";
    std::filesystem::remove(m_Path);
    m_Path = folder.Path() / "Bark.material";
    const std::string loaded = Replaced(kAuthoredFile, "\"doubleSided\": true,",
                                        "\"doubleSided\": true, \"surfaceGraph\": \"Surface.graph\",");
    WriteFile(loaded);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(folder.Path()));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(m_Path));
    const GUID guid = assets.GetRegistry().GetAssetGUID(m_Path);
    assets.RegisterLoadedAsset(guid, MakeShared<MaterialAsset>(guid, m_Path));
    ASSERT_EQ(assets.ReloadAssetNow(guid), ReloadOutcome::Reloaded);

    const std::string pulled = Replaced(loaded, "\"specularIor\": 1.45", "\"specularIor\": 1.6");
    WriteFile(pulled);
    ShaderGraph::SgGraphProperty roughness;
    roughness.Name = "Roughness";
    roughness.Type = "float";
    roughness.DefaultValue = "0.25";
    roughness.IsPublic = true;
    const std::vector<ShaderGraph::SgGraphProperty> properties{roughness};
    Engine::Renderer::MaterialCompiler compiler(assets);
    const std::vector<GUID> updated = compiler.SyncMaterialDocumentsFromShaderGraph(
        graph, &Editor::MaterialRows::WriteMaterialEdit, &properties);
    EXPECT_EQ(updated, std::vector<GUID>{guid});

    EXPECT_EQ(ReadFile(), Replaced(pulled, "\"roughness\": 0.5", "\"roughness\": 0.25"));
    assets.Shutdown();
}

// The project knows the file as this material. A pull changes a value, and the edit of another value keeps it.
TEST_F(MaterialInspectorSaveTests, AnEditAfterAPullOfTheSameMaterialKeepsBothChanges)
{
    ASSERT_NO_FATAL_FAILURE(Register(m_Path, m_Material->GetGUID()));
    const std::string pulled = Replaced(kAuthoredFile, "\"specularIor\": 1.45", "\"specularIor\": 1.6");
    WriteFile(pulled);

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(ReadFile(), Replaced(pulled, "\"roughness\": 0.5", "\"roughness\": 0.25"));
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
}

TEST_F(MaterialInspectorSaveTests, KeyChangedOnDiskAndByTheEditTakesTheEdit)
{
    WriteFile(Replaced(kAuthoredFile, "\"roughness\": 0.5", "\"roughness\": 0.7"));

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(ReadFile(), Replaced(kAuthoredFile, "\"roughness\": 0.5", "\"roughness\": 0.25"));
}

TEST_F(MaterialInspectorSaveTests, LightingModelChangeKeepsAChangeOnDisk)
{
    WriteFile(Replaced(kAuthoredFile, "\"specularIor\": 1.45", "\"specularIor\": 1.6"));
    MaterialDocument edited = m_Material->GetDocument();
    edited.lightingModel = "Unlit";

    ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    MaterialAsset reloaded(GUID::Null(), m_Path);
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(reloaded.GetDocument().lightingModel, "Unlit");
    EXPECT_FLOAT_EQ(std::get<float>(reloaded.GetDocument().properties.at("specularIor")), 1.6f);
}

TEST_F(MaterialInspectorSaveTests, NaNEditIsRefused)
{
    // JSON has no NaN: the text and the check would both read it as null.
    const ErrorLineCounter errors("would not load as the edited material");
    MaterialDocument edited = m_Material->GetDocument();
    edited.properties["roughness"] = std::numeric_limits<float>::quiet_NaN();

    EXPECT_FALSE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

TEST_F(MaterialInspectorSaveTests, FileThatIsNoLongerJsonIsNotWritten)
{
    const std::string broken = Replaced(kAuthoredFile, "\"enableClearCoat\": false", "\"enableClearCoat\": false,");
    WriteFile(broken);
    const ErrorLineCounter errors("the file is not valid JSON (parse error at line");

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), broken);
}

TEST_F(MaterialInspectorSaveTests, FileThatNoLongerLoadsIsNotWritten)
{
    const std::string unsupported = Replaced(kAuthoredFile, "\"schemaVersion\": 3", "\"schemaVersion\": 7");
    WriteFile(unsupported);
    const ErrorLineCounter errors("does not load as a material");

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), unsupported);
}

// A value nested 100,000 deep in a member that the edit does not touch: the save is refused, and the
// editor survives it.
TEST_F(MaterialInspectorSaveTests, FileNestedDeeperThanTheLimitIsNotWritten)
{
    constexpr std::size_t kDepth = 100000;
    const std::string deep = Replaced(kAuthoredFile, "\"doubleSided\": true,",
                                      "\"doubleSided\": true,\n    \"deep\": " + std::string(kDepth, '[') +
                                          std::string(kDepth, ']') + ",");
    WriteFile(deep);
    const ErrorLineCounter errors(
        "more than 256 levels deep. Nest the file's objects and arrays at most 256 levels deep in a text editor");

    CommitRow("Roughness", 0.25f);

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), deep);
}

TEST_F(MaterialInspectorSaveTests, SnapshotIsTheFileAsTheAuthorWroteIt)
{
    // The load fills the StandardPBR defaults in memory only; undo restores the file byte for byte.
    std::vector<std::uint8_t> snapshot;
    ASSERT_TRUE(Editor::MaterialRows::ReadMaterialFileSnapshot(m_Path, snapshot));
    EXPECT_EQ(std::string(snapshot.begin(), snapshot.end()), kAuthoredFile);
    EXPECT_FALSE(Editor::MaterialRows::ReadMaterialFileSnapshot(
        m_Path.parent_path() / (GUID::Generate().ToString() + ".material"), snapshot));
    EXPECT_TRUE(snapshot.empty());
}

// A folder at the material path does not open as a file: snapshot reading fails and clears the output.
TEST_F(MaterialInspectorSaveTests, SnapshotFailsAndClearsOutputWhenThePathIsADirectory)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_material_snapshot_dir")};
    std::vector<std::uint8_t> snapshot;
    ASSERT_TRUE(Editor::MaterialRows::ReadMaterialFileSnapshot(m_Path, snapshot));
    ASSERT_FALSE(snapshot.empty());

    EXPECT_FALSE(Editor::MaterialRows::ReadMaterialFileSnapshot(folder.Path(), snapshot));
    EXPECT_TRUE(snapshot.empty());
    EXPECT_TRUE(Editor::MaterialRows::ReadMaterialFilePropertyKeys(folder.Path()).empty());
}

// A folder at the material path fails to read before any write attempt: the error says the file could not be read.
TEST_F(MaterialInspectorSaveTests, EditWhenMaterialPathIsADirectorySaysCouldNotBeRead)
{
    ASSERT_TRUE(std::filesystem::remove(m_Path));
    ASSERT_TRUE(std::filesystem::create_directory(m_Path));
    const ErrorLineCounter unread("the file could not be read");
    const ErrorLineCounter unwritable("the file cannot be written");

    CommitRow("Roughness", 0.6f);

    EXPECT_TRUE(std::filesystem::is_directory(m_Path));
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(unread.Lines(), 1);
    EXPECT_EQ(unwritable.Lines(), 0);
}

#ifndef _WIN32
// An existing file without read permission is refused rather than overwritten as a non-JSON file.
TEST_F(MaterialInspectorSaveTests, EditOfAnUnreadableFileIsRefusedAndKeepsTheFile)
{
    if (::geteuid() == 0)
        GTEST_SKIP() << "root bypasses file read permissions";
    constexpr auto kAllRead =
        std::filesystem::perms::owner_read | std::filesystem::perms::group_read | std::filesystem::perms::others_read;
    std::filesystem::permissions(m_Path, kAllRead, std::filesystem::perm_options::remove);
    const ErrorLineCounter unread("the file could not be read");

    CommitRow("Roughness", 0.6f);

    std::filesystem::permissions(m_Path, std::filesystem::perms::owner_read, std::filesystem::perm_options::add);
    EXPECT_EQ(unread.Lines(), 1);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
    EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.5f);
}
#endif

// The queue the tests give the material file reads, for the guard's life.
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

// A read that the queue cancels (its job system stopped first) is not an absent file: the save is refused
// and the file keeps its bytes, never written whole.
TEST_F(MaterialInspectorSaveTests, EditWhoseReadIsCancelledIsRefusedAndKeepsTheFile)
{
    ::JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue reads(pool);
    pool.Shutdown();
    const ScopedMaterialFileReadQueue cancelledReads(&reads);
    const ErrorLineCounter unread("the file could not be read");
    const ErrorLineCounter cause("because the Editor is closing. Restart the Editor, then make the edit again");
    const ErrorLineCounter diskAdvice("Check that it exists");

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(unread.Lines(), 1);
    EXPECT_EQ(cause.Lines(), 1);
    EXPECT_EQ(diskAdvice.Lines(), 0);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

// With no file read queue (the engine's core not started or shut down) the save is refused with the line that
// tells the user to restart, not to check the disk, and the file keeps its bytes.
TEST_F(MaterialInspectorSaveTests, EditWithNoFileReadQueueIsRefusedAndKeepsTheFile)
{
    const ScopedMaterialFileReadQueue noQueue(nullptr);
    const ErrorLineCounter unread("the file could not be read");
    const ErrorLineCounter cause("because the Editor is closing. Restart the Editor, then make the edit again");
    const ErrorLineCounter diskAdvice("Check that it exists");

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(unread.Lines(), 1);
    EXPECT_EQ(cause.Lines(), 1);
    EXPECT_EQ(diskAdvice.Lines(), 0);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

// The keys the inspector's unused-values line may name come from the file, in the file's order.
TEST_F(MaterialInspectorSaveTests, PropertyKeysAreTheFilesInItsOrder)
{
    EXPECT_EQ(Editor::MaterialRows::ReadMaterialFilePropertyKeys(m_Path),
              (std::vector<std::string>{"baseColor", "roughness", "emissive", "specularIor", "enableClearCoat"}));
    EXPECT_TRUE(Editor::MaterialRows::ReadMaterialFilePropertyKeys(
                    m_Path.parent_path() / (GUID::Generate().ToString() + ".material"))
                    .empty());
}

TEST_F(MaterialInspectorSaveTests, EraseRemovesTheMemberAndOneSeparator)
{
    MaterialDocument edited = m_Material->GetDocument();
    edited.properties.erase("roughness");
    edited.properties.erase("enableClearCoat");

    ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    EXPECT_EQ(ReadFile(), Replaced(Replaced(kAuthoredFile, "\"roughness\": 0.5,\n        ", ""),
                                   "1.45,\n        \"enableClearCoat\": false", "1.45"));
}

TEST_F(MaterialInspectorSaveTests, UnlitToStandardPbrChangesOnlyTheLightingModel)
{
    const std::string unlit = Replaced(kAuthoredFile, "\"StandardPBR\"", "\"Unlit\"");
    LoadFile(unlit);
    // The Lighting Model row fills the StandardPBR defaults into the document; the load fills the same.
    MaterialDocument edited = m_Material->GetDocument();
    edited.lightingModel = "StandardPBR";
    edited.FillMissingStandardPBRDefaults();

    ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

TEST_F(MaterialInspectorSaveTests, StandardPbrToUnlitLoadsAsTheEditedMaterial)
{
    // An Unlit file loads without the StandardPBR fill, so the filled values the document holds are written.
    MaterialDocument edited = m_Material->GetDocument();
    edited.lightingModel = "Unlit";

    ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    MaterialAsset reloaded(GUID::Null(), m_Path);
    ASSERT_TRUE(reloaded.Load());
    EXPECT_EQ(SerializeMaterialDocument(reloaded.GetDocument()), SerializeMaterialDocument(edited));
}

TEST_F(MaterialInspectorSaveTests, EditedArrayIsWrittenWholeOnOneLine)
{
    const std::string multiLine = Replaced(kAuthoredFile, "[0.8, 0.9, 1.0, 1.0]",
                                           "[\n            0.8,\n            0.9,\n            1.0,\n            1.0\n        ]");
    LoadFile(multiLine);
    MaterialDocument edited = m_Material->GetDocument();
    edited.properties["baseColor"] = std::vector<float>{0.8f, 0.9f, 0.25f, 1.0f};

    ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

    EXPECT_EQ(ReadFile(), Replaced(kAuthoredFile, "[0.8, 0.9, 1.0, 1.0]", "[0.8, 0.9, 0.25, 1.0]"));
}

TEST_F(MaterialInspectorSaveTests, FailedWriteIsLoggedOnceAndTheDocumentKeepsTheFile)
{
    // Windows makes a file read-only only when every write permission goes.
    constexpr auto kAllWrite =
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
    std::filesystem::permissions(m_Path, kAllWrite, std::filesystem::perm_options::remove);
    const ErrorLineCounter errors(m_Path.filename().string());

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(errors.Lines(), 1);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
    EXPECT_FLOAT_EQ(std::get<float>(m_Material->GetDocument().properties.at("roughness")), 0.5f);
}

#if defined(_WIN32)
// Another program holds the file, so it can be neither written past its end nor replaced: the redo keeps
// the file's bytes, the step stays undone, and the log holds one error that names the file.
TEST_F(MaterialInspectorSaveTests, RedoWhoseWriteFailsKeepsTheFileAndTheStepUndone)
{
    // The edit adds a key, so the redo writes past the end of the authored file.
    CommitRow("Metallic", 0.3f);
    ASSERT_EQ(m_History.GetUndoCount(), 1u);
    m_History.Undo();
    ASSERT_EQ(ReadFile(), kAuthoredFile);
    const TestUtils::ScopedFileRangeHold hold(m_Path, std::string(kAuthoredFile).size());
    ASSERT_TRUE(hold.IsHeld());
    const ErrorLineCounter errors(m_Path.filename().string());

    m_History.Redo();

    EXPECT_EQ(ReadFile(), kAuthoredFile) << "the failed redo changed the file";
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "the failed redo counts as done";
    EXPECT_EQ(errors.Lines(), 1) << "the failed redo left no error that names the file";
}

#endif

// A folder that refuses new files: Convert writes nothing, does not show a new asset, and logs one error that names
// the file.
TEST_F(MaterialInspectorSaveTests, ConvertWhoseWriteFailsShowsNoAsset)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("ge_material_convert")};
    const std::filesystem::path source = dir.Path() / "imported.mtlx";
    const std::filesystem::path converted = dir.Path() / "imported.material";
    std::ofstream(source, std::ios::binary) << kMaterialXFile;
    MaterialAsset imported(GUID::Generate(), source);
    ASSERT_TRUE(imported.Load());
    std::vector<std::filesystem::path> shown;
    UIElement root;
    BuildMaterialInspectorUI(&root, &imported, {},
                             [&shown](const std::filesystem::path& path) { shown.push_back(path); });
    Button* convert = FindButton(root, "Convert to .material (editable copy)");
    ASSERT_NE(convert, nullptr) << "the inspector shows no Convert button for the MaterialX material";
    {
        const ScopedNewFilesDenied denied(dir.Path());
        ASSERT_TRUE(denied.IsDenied());
        const ErrorLineCounter errors(converted.filename().string());

        SendClick(*convert);

        EXPECT_FALSE(std::filesystem::exists(converted)) << "the failed convert left a file";
        EXPECT_TRUE(shown.empty()) << "the failed convert showed the file as the new asset";
        EXPECT_EQ(errors.Lines(), 1) << "the failed convert left no error that names the file";
    }
    root.RemoveAllChildren();
}

// A .material that a convert made before and the author then edited: a second Convert keeps its bytes, shows it,
// and says that deleting it gives a fresh copy.
TEST_F(MaterialInspectorSaveTests, ConvertAgainKeepsTheEditedFileAndShowsIt)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("ge_material_convert_again")};
    const std::filesystem::path source = dir.Path() / "imported.mtlx";
    const std::filesystem::path converted = dir.Path() / "imported.material";
    std::ofstream(source, std::ios::binary) << kMaterialXFile;
    std::ofstream(converted, std::ios::binary) << kAuthoredFile;
    MaterialAsset imported(GUID::Generate(), source);
    ASSERT_TRUE(imported.Load());
    std::vector<std::filesystem::path> shown;
    UIElement root;
    BuildMaterialInspectorUI(&root, &imported, {},
                             [&shown](const std::filesystem::path& path) { shown.push_back(path); });
    Button* convert = FindButton(root, "Convert to .material (editable copy)");
    ASSERT_NE(convert, nullptr) << "the inspector shows no Convert button for the MaterialX material";
    const ErrorLineCounter notice("Delete it, then convert again", Logger::LogLevel::Warning);

    SendClick(*convert);

    std::ifstream input(converted, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()), kAuthoredFile)
        << "the convert wrote over the author's file";
    EXPECT_EQ(shown, std::vector<std::filesystem::path>{converted}) << "the convert did not show the existing file";
    EXPECT_EQ(notice.Lines(), 1) << "no line says that the file is there and how to get a fresh copy";
    root.RemoveAllChildren();
}

// A material whose file names its albedo map by the path only, and the picture at that path in the project.
class MaterialTexturePathSaveTests : public MaterialInspectorSaveTests
{
protected:
    void SetUp() override
    {
        MaterialInspectorSaveTests::SetUp();
        m_Folder = "PathOnly" + GUID::Generate().ToString();
        std::filesystem::create_directories(Assets().GetAssetRoot() / m_Folder);
        std::ofstream(Assets().GetAssetRoot() / m_Folder / "bark.png", std::ios::binary) << "a picture";
    }

    void TearDown() override
    {
        MaterialInspectorSaveTests::TearDown();
        Assets().GetRegistry().UnregisterAsset(TextureGuid());
        std::error_code error;
        std::filesystem::remove_all(Assets().GetAssetRoot() / m_Folder, error);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    GUID TextureGuid() const
    {
        return Assets().GetRegistry().GetAssetGUID(Assets().GetAssetRoot() / m_Folder / "bark.png");
    }

    // The authored file with `reference`, JSON text, as its albedo map.
    static std::string FileWith(const std::string& reference)
    {
        return Replaced(kAuthoredFile, std::string("\"") + kAlbedoGuid + "\"", reference);
    }

    std::string PathOf(const std::string& file) const { return "\"" + m_Folder + "/" + file + "\""; }

    std::string m_Folder;
};

// The next save of the material writes the GUID beside the path, so a later rename of the picture keeps the
// reference. The rest of the file stays, and Undo brings back the author's text.
TEST_F(MaterialTexturePathSaveTests, AnEditOfAnotherValueWritesTheGuidBesideThePath)
{
    for (const std::string& reference : {"{ \"path\": " + PathOf("bark.png") + " }", PathOf("bark.png")})
    {
        SCOPED_TRACE(reference);
        const std::string authored = FileWith(reference);
        LoadFile(authored);
        ASSERT_FALSE(TextureGuid().IsNull());
        ASSERT_NE(FindAssetField(m_Root, TextureGuid()), nullptr) << "the slot does not show its texture";

        CommitRow("Roughness", 0.6f);

        const nlohmann::json saved = nlohmann::json::parse(ReadFile());
        EXPECT_EQ(saved.at("textures").at("albedoMap"),
                  nlohmann::json({{"guid", TextureGuid().ToString()}, {"path", m_Folder + "/bark.png"}}));
        nlohmann::json expected = nlohmann::json::parse(authored);
        expected["properties"]["roughness"] = saved.at("properties").at("roughness");
        expected["textures"] = saved.at("textures");
        EXPECT_EQ(saved, expected) << "the save changed another value";
        EXPECT_EQ(m_Material->GetDocument().textures.at("albedoMap"), TextureGuid().ToString())
            << "the reload after the save lost the texture";

        m_History.Undo();
        EXPECT_EQ(ReadFile(), authored);
        EXPECT_EQ(m_Material->GetDocument().textures.at("albedoMap"), TextureGuid().ToString())
            << "the reload after the undo lost the texture";
    }
}

TEST_F(MaterialTexturePathSaveTests, AnEditOfTheSlotKeepsThePath)
{
    for (const std::string& file : {std::string("bark.png"), std::string("lost.png")})
        for (const std::string& reference : {"{ \"path\": " + PathOf(file) + " }", PathOf(file)})
        {
            SCOPED_TRACE(reference);
            LoadFile(FileWith(reference));
            MaterialDocument edited = m_Material->GetDocument();
            edited.textureTransforms["albedoMap"] = {2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 3.0f, 0.0f, 0.0f};

            ASSERT_TRUE(Editor::MaterialRows::WriteMaterialEdit(*m_Material, edited));

            const nlohmann::json saved = nlohmann::json::parse(ReadFile()).at("textures").at("albedoMap");
            ASSERT_TRUE(saved.is_object()) << saved.dump();
            EXPECT_EQ(saved.at("path"), m_Folder + "/" + file) << saved.dump();
            EXPECT_EQ(saved.at("tiling"), nlohmann::json({2.0, 3.0})) << saved.dump();
            EXPECT_EQ(saved.contains("guid"), file == "bark.png") << saved.dump();
        }
}

TEST_F(MaterialTexturePathSaveTests, ANewTextureInTheSlotTakesItsOwnPath)
{
    const std::filesystem::path oak = Assets().GetAssetRoot() / m_Folder / "oak.png";
    std::ofstream(oak, std::ios::binary) << "another picture";
    LoadFile(FileWith("{ \"path\": " + PathOf("bark.png") + " }"));
    AssetField* field = FindAssetField(m_Root, TextureGuid());
    ASSERT_NE(field, nullptr);

    UI::Interaction::DropRequest drop{};
    drop.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{oak}, {}, false});
    field->PerformDrop(drop);
    m_History.CommitPendingEdit();

    const std::string oakGuid = Assets().GetRegistry().GetAssetGUID(oak).ToString();
    EXPECT_EQ(nlohmann::json::parse(ReadFile()).at("textures").at("albedoMap"),
              nlohmann::json({{"guid", oakGuid}, {"path", m_Folder + "/oak.png"}}));
    Assets().GetRegistry().UnregisterAsset(GUID(oakGuid));
}

TEST_F(MaterialTexturePathSaveTests, APathWithoutAFileStaysAndShowsAsMissingUntilItIsCleared)
{
    for (const std::string& reference : {"{ \"path\": " + PathOf("lost.png") + " }", PathOf("lost.png")})
    {
        SCOPED_TRACE(reference);
        const std::string authored = FileWith(reference);
        LoadFile(authored);
        CommitRow("Roughness", 0.6f);
        const std::string saved = Replaced(authored, "\"roughness\": 0.5", "\"roughness\": 0.6");
        EXPECT_EQ(ReadFile(), saved);

        Build();
        AssetField* field = FindFieldShowing(m_Root, "Missing asset");
        ASSERT_NE(field, nullptr) << "the slot reads as empty";
        field->Clear();
        m_History.CommitPendingEdit();
        EXPECT_EQ(ReadFile(), Replaced(saved, reference, "null"));

        m_History.Undo();
        EXPECT_EQ(ReadFile(), saved);
    }
}

// The file got another path in a text editor, and the editor has not loaded it yet. The GUID of the old path does
// not belong beside the new one.
TEST_F(MaterialTexturePathSaveTests, APathChangedOnDiskTakesNoGuidOfTheOldPath)
{
    LoadFile(FileWith("{ \"path\": " + PathOf("bark.png") + " }"));
    WriteFile(FileWith("{ \"path\": " + PathOf("oak.png") + " }"));

    CommitRow("Roughness", 0.6f);

    EXPECT_EQ(nlohmann::json::parse(ReadFile()).at("textures").at("albedoMap"),
              nlohmann::json({{"path", m_Folder + "/oak.png"}}));
}

// The GUID that a save writes beside the path names the same texture, so the step's title and details leave it out.
TEST_F(MaterialTexturePathSaveTests, TheHistoryNamesOnlyTheEditedValue)
{
    LoadFile(FileWith("{ \"path\": " + PathOf("bark.png") + " }"));
    std::vector<std::uint8_t> before;
    ASSERT_TRUE(Editor::MaterialRows::ReadMaterialFileSnapshot(m_Path, before));
    CommitRow("Roughness", 0.6f);
    std::vector<std::uint8_t> after;
    ASSERT_TRUE(Editor::MaterialRows::ReadMaterialFileSnapshot(m_Path, after));
    ASSERT_NE(ReadFile().find(TextureGuid().ToString()), std::string::npos) << "the save wrote no GUID";

    EXPECT_EQ(Editor::HistoryValueFormatter::ChangedMaterialFields(before, after, m_Path),
              std::vector<std::string>{"Roughness"});
}

TEST_F(MaterialTexturePathSaveTests, AMaterialXFileKeepsItsTextureAfterAnEdit)
{
    const std::filesystem::path path = Assets().GetAssetRoot() / m_Folder / "Imported.mtlx";
    std::ofstream(path, std::ios::binary) << R"(<materialx version="1.39">
      <image name="base" type="color3"><input name="file" type="filename" value="bark.png"/></image>
      <open_pbr_surface name="M" type="surfaceshader">
        <input name="base_color" type="color3" nodename="base"/>
      </open_pbr_surface></materialx>)";
    // The scan of the project registers the picture before a user can edit the material.
    ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(path.parent_path() / "bark.png").IsOk());
    MaterialAsset material(GUID::Generate(), path);
    Editor::MaterialRows::ReloadMaterial(material);
    EXPECT_EQ(material.GetDocument().textures.at("albedoMap"), TextureGuid().ToString());
}

// A class a test sets on a control before an action: a rebuild replaces the control, and the new one lacks it.
constexpr const char* kWatchedClass = "test-watched";

// Material inspectors inline under a component, hosted by a UIManager so that the rebuilds they post run.
// Each inspector is built into its own root under the manager's root.
class MaterialInspectorInlineTests : public MaterialInspectorSaveTests
{
protected:
    void SetUp() override
    {
        MaterialInspectorSaveTests::SetUp();
        m_Ui = std::make_unique<UIManager>(nullptr);
        auto host = std::make_unique<UIElement>();
        m_Host = host.get();
        m_Ui->SetRoot(std::move(host));
        m_InlineRoot = AddInspector(*m_Material);
    }

    void TearDown() override
    {
        m_Ui.reset();
        m_Other.reset();
        if (!m_OtherPath.empty())
        {
            std::error_code error;
            std::filesystem::remove(m_OtherPath, error);
        }
        MaterialInspectorSaveTests::TearDown();
    }

    // Builds an inline inspector of `material` into a new root under the manager's root.
    UIElement* AddInspector(MaterialAsset& material)
    {
        auto root = std::make_unique<UIElement>();
        UIElement* raw = root.get();
        m_Host->AddChild(std::move(root));
        BuildMaterialInspectorUI(
            raw, &material,
            [this](std::uint32_t, float, ColorPickerCallbacks callbacks) { m_Picker = std::move(callbacks); }, {},
            &m_History, /*inlineEmbed=*/true);
        return raw;
    }

    // Destroys the inspector built into `root`, as a new selection does.
    void RemoveInspector(UIElement* root) { m_Host->RemoveChild(root); }

    // Runs the rebuilds the inspectors posted.
    void Settle() { m_Ui->GetDispatcher()->Drain(); }

    static Dropdown* RowDropdown(UIElement& inspector, const std::string& label)
    {
        UIElement* row = FindLabeledRow(inspector, label);
        return row ? FindFirst<Dropdown>(*row) : nullptr;
    }

    static std::string RowText(UIElement& inspector, const std::string& label)
    {
        Dropdown* dropdown = RowDropdown(inspector, label);
        return dropdown ? dropdown->GetHeaderLabel()->GetText() : std::string("<no row>");
    }

    // A second material in its own file, loaded like the first.
    MaterialAsset& OtherMaterial()
    {
        m_OtherPath = std::filesystem::temp_directory_path() / (GUID::Generate().ToString() + ".material");
        std::ofstream(m_OtherPath, std::ios::binary) << kAuthoredFile;
        m_Other = std::make_unique<MaterialAsset>(GUID::Generate(), m_OtherPath);
        EXPECT_TRUE(m_Other->Load());
        return *m_Other;
    }

    std::optional<ColorPickerCallbacks> m_Picker;
    std::unique_ptr<UIManager> m_Ui;
    UIElement* m_Host = nullptr;
    UIElement* m_InlineRoot = nullptr;
    std::filesystem::path m_OtherPath;
    std::unique_ptr<MaterialAsset> m_Other;
};

TEST_F(MaterialInspectorInlineTests, UndoAndRedoOfABlendPickShowTheirRows)
{
    ASSERT_EQ(RowText(*m_InlineRoot, "Blend"), "Alpha");
    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();
    ASSERT_EQ(RowText(*m_InlineRoot, "Blend"), "Additive");
    ASSERT_EQ(RowText(*m_InlineRoot, "Alpha Mode"), "Blend");

    m_History.Undo();
    Settle();
    EXPECT_EQ(RowText(*m_InlineRoot, "Blend"), "Alpha");
    EXPECT_EQ(RowText(*m_InlineRoot, "Alpha Mode"), "Opaque");

    m_History.Redo();
    Settle();
    EXPECT_EQ(RowText(*m_InlineRoot, "Blend"), "Additive");
    EXPECT_EQ(RowText(*m_InlineRoot, "Alpha Mode"), "Blend");
}

TEST_F(MaterialInspectorInlineTests, InspectorBuiltAfterThePickShowsUndoAndRedo)
{
    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();
    RemoveInspector(m_InlineRoot);
    UIElement* second = AddInspector(*m_Material);
    ASSERT_EQ(RowText(*second, "Blend"), "Additive");

    m_History.Undo();
    Settle();
    EXPECT_EQ(RowText(*second, "Blend"), "Alpha");
    EXPECT_EQ(RowText(*second, "Alpha Mode"), "Opaque");

    m_History.Redo();
    Settle();
    EXPECT_EQ(RowText(*second, "Blend"), "Additive");
    EXPECT_EQ(RowText(*second, "Alpha Mode"), "Blend");
}

TEST_F(MaterialInspectorInlineTests, UndoOfAPatternSymmetryPickShowsItsRow)
{
    ASSERT_EQ(RowText(*m_InlineRoot, "Pattern Symmetry"), "None");
    RowDropdown(*m_InlineRoot, "Pattern Symmetry")->SetSelectedValue("Square");
    Settle();
    ASSERT_EQ(RowText(*m_InlineRoot, "Pattern Symmetry"), "Square");

    m_History.Undo();
    Settle();
    EXPECT_EQ(RowText(*m_InlineRoot, "Pattern Symmetry"), "None");
}

TEST_F(MaterialInspectorInlineTests, ForwardEditRebuildsOnlyItsOwnInspector)
{
    UIElement* second = AddInspector(*m_Material);
    Dropdown* secondBlend = RowDropdown(*second, "Blend");
    ASSERT_NE(secondBlend, nullptr);
    secondBlend->AddClass(kWatchedClass);

    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();

    EXPECT_EQ(RowText(*m_InlineRoot, "Blend"), "Additive");
    Dropdown* secondAfter = RowDropdown(*second, "Blend");
    ASSERT_NE(secondAfter, nullptr);
    EXPECT_TRUE(secondAfter->HasClass(kWatchedClass)) << "the forward edit rebuilt another inspector";
}

TEST_F(MaterialInspectorInlineTests, UndoAfterTheInspectorIsGoneRestoresTheFile)
{
    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();
    ASSERT_NE(ReadFile(), kAuthoredFile);
    RemoveInspector(m_InlineRoot);
    m_InlineRoot = nullptr;

    m_History.Undo();
    Settle();

    EXPECT_EQ(ReadFile(), kAuthoredFile);
    EXPECT_TRUE(m_Host->GetChildren().empty());
}

// A person opens the color of the material, selects another object and this one again, and then applies the color.
TEST_F(MaterialInspectorInlineTests, ApplyAfterAnotherSelectionWritesTheFileAndShowsInTheNextInspector)
{
    ASSERT_NO_FATAL_FAILURE(PressColorText(*m_InlineRoot, "Base Color"));
    ASSERT_TRUE(m_Picker.has_value());
    // The next inspector is built first: it must not get the memory of the one that goes.
    UIElement* next = AddInspector(*m_Material);
    RemoveInspector(m_InlineRoot);
    m_InlineRoot = next;

    m_Picker->onValueChanging(0xFF336699u, 1.0f);
    m_Picker->onApply(0xFF336699u, 1.0f);
    Settle();

    ASSERT_NO_FATAL_FAILURE(ExpectPickedBaseColor(ReadFile()));
    EXPECT_EQ(FindColorText(*m_InlineRoot, "Base Color")->GetText(), "(0.20, 0.40, 0.60, 1.00)");
}

// A pick that is not saved leaves no preview behind.
TEST_F(MaterialInspectorInlineTests, ARefusedPickTakesItsPreviewBack)
{
    ASSERT_NO_FATAL_FAILURE(PressColorText(*m_InlineRoot, "Base Color"));
    ASSERT_TRUE(m_Picker.has_value());
    const std::string before = FindColorText(*m_InlineRoot, "Base Color")->GetText();
    m_Material->Unload();
    m_Picker->onValueChanging(0xFF336699u, 1.0f);
    ASSERT_EQ(FindColorText(*m_InlineRoot, "Base Color")->GetText(), "(0.20, 0.40, 0.60, 1.00)");

    m_Picker->onApply(0xFF336699u, 1.0f);
    Settle();
    EXPECT_EQ(FindColorText(*m_InlineRoot, "Base Color")->GetText(), before);
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

// A color pick builds the inspector again. The next edit in it is still an undo step.
TEST_F(MaterialInspectorInlineTests, AnEditAfterAColorPickIsAnUndoStep)
{
    ASSERT_NO_FATAL_FAILURE(PressColorText(*m_InlineRoot, "Base Color"));
    ASSERT_TRUE(m_Picker.has_value());
    m_Picker->onApply(0xFF336699u, 1.0f);
    Settle();
    ASSERT_EQ(FindColorText(*m_InlineRoot, "Base Color")->GetText(), "(0.20, 0.40, 0.60, 1.00)");
    const std::string picked = ReadFile();

    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();
    ASSERT_EQ(m_History.GetUndoCount(), 2u) << "the pick is the first step";
    m_History.Undo();
    EXPECT_EQ(ReadFile(), picked);
}

TEST_F(MaterialInspectorInlineTests, UndoRebuildsOnlyTheInspectorsOfItsMaterial)
{
    UIElement* other = AddInspector(OtherMaterial());
    UIElement* otherRow = FindRow(*other, "Roughness");
    ASSERT_NE(otherRow, nullptr);
    auto* otherField = FindFirst<FloatField>(*otherRow);
    ASSERT_NE(otherField, nullptr);
    otherField->AddClass(kWatchedClass);
    RowDropdown(*m_InlineRoot, "Blend")->SetSelectedValue("Additive");
    Settle();

    m_History.Undo();
    Settle();

    EXPECT_EQ(RowText(*m_InlineRoot, "Blend"), "Alpha");
    UIElement* otherRowAfter = FindRow(*other, "Roughness");
    ASSERT_NE(otherRowAfter, nullptr);
    auto* otherFieldAfter = FindFirst<FloatField>(*otherRowAfter);
    ASSERT_NE(otherFieldAfter, nullptr);
    EXPECT_TRUE(otherFieldAfter->HasClass(kWatchedClass)) << "the other material's inspector was rebuilt";
}

// A material that the asset manager loads from a registered folder.
class MaterialStepTitleTests : public ::testing::Test
{
protected:
    static constexpr const char* kSourceAlias = "material-step-title-tests";

    static void SetUpTestSuite()
    {
        auto& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        s_Root = TestUtils::MakeUniqueTempDirectory("ge_material_step_title");
        AssetSourceDesc source{};
        source.Alias = kSourceAlias;
        source.Root = s_Root;
        source.RequiresScan = false;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        auto removed = std::make_shared<bool>(false);
        if (assets.BeginUnregisterSource(kSourceAlias, [removed](bool) { *removed = true; }))
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!*removed && std::chrono::steady_clock::now() < deadline)
            {
                assets.Update();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        std::error_code error;
        std::filesystem::remove_all(s_Root, error);
    }

    static std::filesystem::path s_Root;
};

std::filesystem::path MaterialStepTitleTests::s_Root;

// Another program is halfway through its write of an imported material when the editor reloads it, and the person
// edits a row meanwhile. The edit must not put a new material file in the place of the import.
TEST_F(MaterialInspectorSaveTests, AnEditAfterAFailedReloadKeepsAnImportedFile)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("ge_material_failed_reload")};
    const std::filesystem::path path = dir.Path() / "imported.mtlx";
    const auto write = [&path](const std::string& text) { std::ofstream(path, std::ios::binary) << text; };
    write(kMaterialXFile);
    MaterialAsset imported(GUID::Generate(), path);
    ASSERT_TRUE(imported.Load());
    UIElement root;
    BuildMaterialInspectorUI(&root, &imported, {}, {}, &m_History);
    UIElement* row = FindRow(root, "Roughness");
    ASSERT_NE(row, nullptr);
    auto* roughness = FindFirst<FloatField>(*row);
    ASSERT_NE(roughness, nullptr);

    const std::string half = std::string(kMaterialXFile).substr(0, 120);
    write(half);
    ASSERT_EQ(imported.Reload(), ReloadOutcome::Failed);
    roughness->SetValueWithoutNotify(0.6f);
    roughness->NotifyValueChanging();
    roughness->NotifyValueChanged();
    m_History.CommitPendingEdit();

    String text;
    ASSERT_TRUE(ReadFileTextShared(path, text));
    EXPECT_EQ(std::string(text), half) << "the edit wrote over the import";
    EXPECT_TRUE(imported.GetDocument().shaderLocked) << "the material lost what it had before the reload";
    EXPECT_TRUE(imported.GetDocument().properties.contains("baseColor"));
    root.RemoveAllChildren();
}

// A merge leaves its conflict markers at the top of a material that has an undo step. Neither the next edit nor Undo
// takes the merge out of the file. Undo keeps the step, so it works when the file is repaired.
TEST_F(MaterialInspectorSaveTests, AnEditAndAnUndoAfterAFailedReloadKeepAMergedFile)
{
    CommitRow("Roughness", 0.6f);
    const std::string edited = ReadFile();
    const std::string merged = "<<<<<<< HEAD\n" + edited;
    std::ofstream(m_Path, std::ios::binary) << merged;
    ASSERT_EQ(m_Material->Reload(), ReloadOutcome::Failed);

    CommitRow("Roughness", 0.9f);
    EXPECT_EQ(ReadFile(), merged);
    EXPECT_FALSE(m_History.Undo());
    EXPECT_EQ(ReadFile(), merged);

    std::ofstream(m_Path, std::ios::binary) << edited;
    ASSERT_EQ(m_Material->Reload(), ReloadOutcome::Reloaded);
    EXPECT_TRUE(m_History.Undo()) << m_History.GetLastError();
    EXPECT_EQ(ReadFile(), kAuthoredFile);
}

// A pull changes the file after an edit, and the editor reads it. The undo asks before it takes the pull away, and the
// redo after Undo Anyway brings the pull back.
TEST_F(MaterialInspectorSaveTests, AnUndoAsksBeforeItTakesAPullAway)
{
    CommitRow("Roughness", 0.6f);
    const std::string pulled = Replaced(ReadFile(), "\"specularIor\": 1.45", "\"specularIor\": 1.6");
    std::ofstream(m_Path, std::ios::binary) << pulled;
    ASSERT_EQ(m_Material->Reload(), ReloadOutcome::Reloaded);

    EXPECT_FALSE(m_History.Undo());
    EXPECT_EQ(ReadFile(), pulled);
    EXPECT_EQ(m_History.GetUndoCount(), 1u);
    ASSERT_TRUE(m_History.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *m_History.GetRefusal();
    EXPECT_NE(refusal.Text.find(m_Path.filename().string()), std::string::npos) << refusal.Text;

    EXPECT_TRUE(m_History.ReplayAnyway(refusal)) << m_History.GetLastError();
    EXPECT_EQ(ReadFile(), kAuthoredFile);
    EXPECT_TRUE(m_History.Redo()) << m_History.GetLastError();
    EXPECT_EQ(ReadFile(), pulled);
}

// The first tiling cell of the inspector.
FloatField* FindTilingCell(UIElement& root)
{
    if (auto* field = dynamic_cast<FloatField*>(&root); field && field->HasClass("material-tiling-cell"))
        return field;
    for (const auto& child : root.GetChildren())
        if (auto* field = FindTilingCell(*child))
            return field;
    return nullptr;
}

// A person types into a tiling cell while a pull changes the file. The step holds only what the cell wrote, so its undo
// gives the pull back. A pull with conflict markers takes no edit, so there is no step.
TEST_F(MaterialInspectorSaveTests, AnUndoOfATilingEditKeepsAPullThatCameWhileItWasOpen)
{
    for (const bool isMerge : {false, true})
    {
        SCOPED_TRACE(isMerge ? "conflict markers" : "a file that loads");
        LoadFile(kAuthoredFile);
        FloatField* cell = FindTilingCell(m_Root);
        ASSERT_NE(cell, nullptr);
        cell->SetValueWithoutNotify(2.0f);
        cell->NotifyValueChanging();
        const std::string pulled = isMerge ? "<<<<<<< HEAD\n" + std::string(kAuthoredFile)
                                           : Replaced(kAuthoredFile, "\"roughness\": 0.5", "\"roughness\": 0.7");
        WriteFile(pulled);
        cell->NotifyValueChanged();
        EXPECT_EQ(ReadFile() == pulled, isMerge);
        EXPECT_EQ(m_History.GetUndoCount(), isMerge ? 0u : 1u);
        m_History.Undo();
        EXPECT_EQ(ReadFile(), pulled);
        m_History.Clear();
    }
}

// An unlit material, whose load adds no default values that a save would look for in the file.
constexpr const char* kUnlitFile = R"({
    "schemaVersion": 3,
    "materialName": "Sign",
    "lightingModel": "Unlit",
    "properties": { "baseColor": [0.8, 0.9, 1.0, 1.0], "glow": 2.5, "speed": 0.25 }
}
)";

// Opens the color picker of `material` by its row, in an inspector that is gone when this returns.
void OpenColorPickerOf(MaterialAsset& material, std::optional<ColorPickerCallbacks>& picker)
{
    UIElement root;
    BuildMaterialInspectorUI(
        &root, &material,
        [&picker](std::uint32_t, float, ColorPickerCallbacks callbacks) { picker = std::move(callbacks); }, {}, nullptr,
        /*inlineEmbed=*/true);
    ASSERT_NO_FATAL_FAILURE(PressColorText(root, "Base Color"));
    ASSERT_TRUE(picker.has_value());
}

std::string TextOf(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// An unload empties the material while its picker is open. A pick must not save the empty material over the file.
TEST_F(MaterialStepTitleTests, APickerKeepsItsMaterialUntilItClosesAndSavesNoEmptyOne)
{
    const std::filesystem::path path = s_Root / "sign.material";
    std::ofstream(path, std::ios::binary) << kUnlitFile;
    auto material = std::make_shared<MaterialAsset>(GUID::Generate(), path);
    ASSERT_TRUE(material->Load());
    const GUID guid = material->GetGUID();
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(guid, material);
    const WeakPtr<MaterialAsset> alive = material;
    std::optional<ColorPickerCallbacks> picker;
    ASSERT_NO_FATAL_FAILURE(OpenColorPickerOf(*material, picker));
    material.reset();
    assets.UnloadAsset(guid);
    ASSERT_EQ(assets.GetAsset(guid), nullptr) << "control";
    ASSERT_FALSE(alive.expired()) << "the picker edits a material that is gone";

    picker->onApply(0xFF336699u, 1.0f);
    EXPECT_EQ(TextOf(path), kUnlitFile);
    picker.reset();
    EXPECT_TRUE(alive.expired()) << "a closed picker holds the material";
}

// After an unload another object can hold the material, and the inspector shows that one.
TEST_F(MaterialStepTitleTests, APickEditsTheObjectThatTheEditorHoldsNow)
{
    const std::filesystem::path path = s_Root / "twice.material";
    std::ofstream(path, std::ios::binary) << kUnlitFile;
    const GUID guid = GUID::Generate();
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto first = std::make_shared<MaterialAsset>(guid, path);
    ASSERT_TRUE(first->Load());
    assets.RegisterLoadedAsset(guid, first);
    std::optional<ColorPickerCallbacks> picker;
    ASSERT_NO_FATAL_FAILURE(OpenColorPickerOf(*first, picker));
    assets.UnloadAsset(guid);
    auto second = std::make_shared<MaterialAsset>(guid, path);
    ASSERT_TRUE(second->Load());
    assets.RegisterLoadedAsset(guid, second);
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>());
    BuildMaterialInspectorUI(ui.GetRootElement(), second.get(), {}, {}, nullptr, /*inlineEmbed=*/true);

    picker->onApply(0xFF336699u, 1.0f);
    ui.GetDispatcher()->Drain();
    EXPECT_NEAR(std::get<std::vector<float>>(second->GetDocument().properties.at("baseColor")).at(1), 0.4f, 0.001f);
    EXPECT_EQ(FindColorText(*ui.GetRootElement(), "Base Color")->GetText(), "(0.20, 0.40, 0.60, 1.00)");
    ASSERT_NO_FATAL_FAILURE(ExpectPickedBaseColor(TextOf(path)));
    nlohmann::json saved = nlohmann::json::parse(TextOf(path));
    const nlohmann::json before = nlohmann::json::parse(kUnlitFile);
    saved["properties"]["baseColor"] = before.at("properties").at("baseColor");
    EXPECT_EQ(saved, before) << "the pick lost another value of the file";
    assets.UnloadAsset(guid);
}

// An imported file has no JSON: an empty material over it would lose the whole import. A reload of a half-written file
// empties the material too, and a deleted file stays deleted.
TEST_F(MaterialStepTitleTests, APickLeavesTheFileOfAMaterialThatIsNotLoaded)
{
    const std::filesystem::path path = s_Root / "imported.mtlx";
    const auto write = [&path](const std::string& text) { std::ofstream(path, std::ios::binary) << text; };
    write(kMaterialXFile);
    MaterialAsset material(GUID::Generate(), path);
    ASSERT_TRUE(material.Load());
    ASSERT_TRUE(material.GetDocument().shaderLocked) << "control: an imported material";
    std::optional<ColorPickerCallbacks> picker;
    ASSERT_NO_FATAL_FAILURE(OpenColorPickerOf(material, picker));
    const ErrorLineCounter warnings("is not saved, because the file is not loaded", Logger::LogLevel::Warning);

    material.Unload();
    picker->onApply(0xFF336699u, 1.0f);
    EXPECT_EQ(TextOf(path), kMaterialXFile);

    const std::string half = std::string(kMaterialXFile).substr(0, 120);
    write(half);
    ASSERT_FALSE(material.Load());
    picker->onApply(0xFF336699u, 1.0f);
    EXPECT_EQ(TextOf(path), half);

    std::error_code error;
    std::filesystem::remove(path, error);
    material.Unload();
    picker->onApply(0xFF336699u, 1.0f);
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(warnings.Lines(), 3);

    write(kMaterialXFile);
    ASSERT_TRUE(material.Load());
    picker->onApply(0xFF336699u, 1.0f);
    EXPECT_NE(TextOf(path), kMaterialXFile) << "control: a loaded material takes the pick";
}

TEST_F(MaterialStepTitleTests, BlendPickStepIsNamedForTheRowWithTheSpelledName)
{
    const std::filesystem::path path = s_Root / "Mixed_Case_Paint.material";
    std::ofstream(path, std::ios::binary) << kAuthoredFile;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(path));
    auto loaded = std::make_shared<SharedPtr<Asset>>();
    auto done = std::make_shared<bool>(false);
    (void)assets.LoadAsset(assets.GetRegistry().GetAssetGUID(path),
                           [loaded, done](Result<SharedPtr<Asset>, AssetError> result)
                           {
                               if (result.IsOk())
                                   *loaded = result.Value();
                               *done = true;
                           });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!*done && std::chrono::steady_clock::now() < deadline)
    {
        assets.Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(*done) << "the material did not load";
    auto* material = dynamic_cast<MaterialAsset*>(loaded->get());
    ASSERT_NE(material, nullptr);

    Editor::UndoRedoService history;
    UIElement root;
    BuildMaterialInspectorUI(&root, material, {}, {}, &history, /*inlineEmbed=*/true);
    UIElement* row = FindLabeledRow(root, "Blend");
    ASSERT_NE(row, nullptr);
    FindFirst<Dropdown>(*row)->SetSelectedValue("Additive");

    EXPECT_EQ(history.GetNextUndoStep().Title, "Mixed_Case_Paint: Blend");
    root.RemoveAllChildren();
}
