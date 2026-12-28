// The particle stack asset inspector with a processor type registered from outside the particle
// module: its section, its parameter rows and its entry in the Add Processor picker all come from
// the descriptor it registered, and editing a row saves the stack file with one undo step.

#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Assets/SourceAssetSaveFailure.h"
#include <gtest/gtest.h>

#include "ECS/Reflection.h"
#include "Input/KeyCodes.h"
#include "InspectorRegistry.h"
#include "Inspectors/Particles/ParticleProcessorSearchProvider.h"
#include "Inspectors/Particles/ParticleStack/ParticleStackEditor.h"
#include "Inspectors/Particles/ParticleStack/ParticleStackInspector.h"
#include "Inspectors/Particles/ParticleStack/ParticleStackReference.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "Particles/Processors/ParticlePropertyProcessor.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"
#include "TestTempDir.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Checkbox.h"
#include "UI/Controls/MaskField.h"
#include "UI/Internal/MaskFieldAccess.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIEvents.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include <any>
#include <sstream>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ParticleStackInspectorTestTypes
{
struct WindParameters
{
    float Strength = 1.0f;
};

// As large as the parameters of a color, so that a write meant for those stays inside the block.
struct WideParameters
{
    float Strength = 1.0f;
    GameEngine::Particles::ParticlePropertyParameters Rest;
};
} // namespace ParticleStackInspectorTestTypes

GE_REFLECT(ParticleStackInspectorTestTypes::WindParameters, Strength);
GE_REFLECT(ParticleStackInspectorTestTypes::WideParameters, Strength);

using namespace GameEngine;
using namespace GameEngine::Particles;

namespace
{
constexpr int kControlModifier = 0x0002;

constexpr ParticleParameterField kWindFields[] = {
    {.Name = "Strength", .Label = "Wind Strength", .Tooltip = "Units per second squared", .Kind = ParticleParameterKind::Float, .Minimum = 0.0f},
};

void ExecuteWind(ParticleProcessorContext& context)
{
    const float push = context.Params<ParticleStackInspectorTestTypes::WindParameters>().Strength * context.DeltaTime;
    auto velocities = context.Channels.Velocities();
    for (const uint32 index : context.Particles)
        velocities[index].x += push;
}

template <typename Parameters = ParticleStackInspectorTestTypes::WindParameters>
void RegisterWindProcessor(const char* id = "test.wind", const char* name = "Test Wind")
{
    if (ParticleProcessorRegistry::Find(id))
        return;
    ParticleProcessorDescriptor descriptor;
    descriptor.Id = id;
    descriptor.DisplayName = name;
    descriptor.Description = "Pushes particles along X";
    descriptor.IconClass = "particle-choice-noise";
    descriptor.Category = "Tests";
    descriptor.Stages = StageBit(ParticleStage::Update);
    descriptor.DefaultStage = ParticleStage::Update;
    descriptor.Reads = ChannelBits(ParticleChannel::Velocity);
    descriptor.Writes = ChannelBits(ParticleChannel::Velocity);
    descriptor.Execute = ExecuteWind;
    BindParticleParameters<Parameters>(descriptor, kWindFields);
    ParticleProcessorRegistry::Register(descriptor);
}

template <typename T>
T* FindUnder(UIElement& node, bool (*matches)(const T&, const std::string&), const std::string& text)
{
    for (const auto& child : node.GetChildren())
    {
        if (auto* typed = dynamic_cast<T*>(child.get()); typed && matches(*typed, text))
            return typed;
        if (T* found = FindUnder<T>(*child, matches, text))
            return found;
    }
    return nullptr;
}

bool HasTitle(const Foldout& section, const std::string& title)
{
    return section.GetTitle() == title;
}

bool HasText(const Label& label, const std::string& text)
{
    return label.GetText() == text;
}

bool IsAny(const FloatField&, const std::string&)
{
    return true;
}

bool IsAnyInput(const TextInput&, const std::string&)
{
    return true;
}

// The float field of the row `rowLabel` names, under `section`.
FloatField* RowField(Foldout& section, const std::string& rowLabel)
{
    Label* label = FindUnder<Label>(section, HasText, rowLabel);
    for (UIElement* around = label ? label->GetParent() : nullptr; around && around != &section;
         around = around->GetParent())
        if (FloatField* field = FindUnder<FloatField>(*around, IsAny, {}))
            return field;
    return nullptr;
}

bool IsAnyMask(const MaskField&, const std::string&)
{
    return true;
}

// The flags field of the row `rowLabel` names, under `section`.
MaskField* RowMask(Foldout& section, const std::string& rowLabel)
{
    Label* label = FindUnder<Label>(section, HasText, rowLabel);
    for (UIElement* around = label ? label->GetParent() : nullptr; around && around != &section;
         around = around->GetParent())
        if (MaskField* field = FindUnder<MaskField>(*around, IsAnyMask, {}))
            return field;
    return nullptr;
}

std::string ReadFile(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

// The wind strength the stack file holds.
float StoredStrength(const std::filesystem::path& file)
{
    ParticleStackAsset stored(GUID::Generate(), file);
    if (!stored.Load())
        return -1.0f;
    const auto* wind = FindProcessor(*stored.Document(), 3);
    return wind ? wind->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength : -1.0f;
}

void CollectResults(std::vector<SearchResultItem>& into, std::vector<SearchResultItem> results, bool)
{
    into = std::move(results);
}

void SetGustToFour(StackDocument& document)
{
    FindProcessor(document, 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength = 4.0f;
}
} // namespace

TEST(ParticleStackInspector, AProcessorRegisteredOutsideTheModuleGetsItsSectionRowsAndPickerEntry)
{
    RegisterWindProcessor();
    RegisterParticleStackInspector();

    const char* source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"test.wind","id":3,"label":"Gust","stage":"update","parameters":{"strength":2.5}}]}]})";
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_stack_inspector.particlestack";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << source;
    }
    auto asset = std::make_shared<ParticleStackAsset>(GUID::Generate(), file);
    ASSERT_TRUE(asset->Load()) << asset->Diagnostics().front().Message;

    Editor::UndoRedoService undo;
    UIElement root;
    InspectorContext context{};
    context.Parent = &root;
    context.Object = asset.get();
    context.Undo = &undo;
    auto* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::ParticleStack);
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);

    Foldout* section = FindUnder<Foldout>(root, HasTitle, "Update \xC2\xB7 Gust");
    ASSERT_NE(section, nullptr);
    EXPECT_EQ(section->GetIconClass(), "particle-choice-noise");
    FloatField* strength = RowField(*section, "Wind Strength");
    ASSERT_NE(strength, nullptr);
    EXPECT_FLOAT_EQ(strength->GetValue(), 2.5f);

    TextInput* editor = FindUnder<TextInput>(*strength, IsAnyInput, {});
    ASSERT_NE(editor, nullptr);
    strength->OnFocusChanged(true);
    editor->OnKey(Input::kKeyCode_A, kControlModifier, nullptr);
    editor->OnChar(static_cast<unsigned char>('4'));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_FLOAT_EQ(StoredStrength(file), 4.0f);
    EXPECT_FLOAT_EQ(FindProcessor(*asset->Document(), 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength,
                    4.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 2.5f);
    EXPECT_FLOAT_EQ(FindProcessor(*asset->Document(), 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength,
                    2.5f);

    ParticleInspectors::ParticleProcessorSearchProvider picker;
    std::vector<SearchResultItem> results;
    picker.BeginSearch("wind", [&results](std::vector<SearchResultItem> found, bool complete)
                       { CollectResults(results, std::move(found), complete); });
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().Label, "Test Wind");
    EXPECT_EQ(results.front().Detail, "Tests");
    EXPECT_EQ(results.front().Icon.CssClass, "particle-choice-noise");
    const auto* type = std::any_cast<std::string>(&results.front().UserData);
    ASSERT_NE(type, nullptr);
    EXPECT_EQ(*type, "test.wind");
    std::filesystem::remove(file);
}

// A colour's channel rows sit under its swatch row. Committing a channel asks the inspector to rebuild,
// and the rebuilt swatch row prints the colour the file now stores, not the one it was built with.
TEST(ParticleStackInspector, AColourChannelEditShowsTheStoredColourBesideItsSwatch)
{
    RegisterParticleStackInspector();
    const char* source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"property","id":3,"label":"Tint","stage":"birth","parameters":{"target":"color","operation":"set",)"
        R"("value":[{"mode":"constant","value":0.55},{"mode":"constant","value":0.55},)"
        R"({"mode":"constant","value":0.55},{"mode":"constant","value":1}]}}]}]})";
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_stack_swatch.particlestack";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << source;
    }
    auto asset = std::make_shared<ParticleStackAsset>(GUID::Generate(), file);
    ASSERT_TRUE(asset->Load()) << asset->Diagnostics().front().Message;

    Editor::UndoRedoService undo;
    UIElement root;
    int refreshes = 0;
    InspectorContext context{};
    context.Parent = &root;
    context.Object = asset.get();
    context.Undo = &undo;
    context.RequestInspectorRefresh = [&refreshes] { ++refreshes; };
    auto* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::ParticleStack);
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);

    const std::string before = "(0.55, 0.55, 0.55) \xC2\xB7 Alpha 1.00";
    ASSERT_NE(FindUnder<Label>(root, HasText, before), nullptr);
    Foldout* section = FindUnder<Foldout>(root, HasTitle, "Birth \xC2\xB7 Tint");
    ASSERT_NE(section, nullptr);
    FloatField* red = RowField(*section, "Value Red");
    ASSERT_NE(red, nullptr);
    TextInput* editor = FindUnder<TextInput>(*red, IsAnyInput, {});
    ASSERT_NE(editor, nullptr);
    red->OnFocusChanged(true);
    editor->OnKey(Input::kKeyCode_A, kControlModifier, nullptr);
    editor->OnChar(static_cast<unsigned char>('0'));
    editor->OnChar(static_cast<unsigned char>('.'));
    editor->OnChar(static_cast<unsigned char>('5'));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(refreshes, 1) << "a committed colour channel asks for the rebuild that redraws the swatch row";

    root.RemoveAllChildren();
    (*inspector)(context);
    EXPECT_NE(FindUnder<Label>(root, HasText, "(0.50, 0.55, 0.55) \xC2\xB7 Alpha 1.00"), nullptr);
    EXPECT_EQ(FindUnder<Label>(root, HasText, before), nullptr);
    std::filesystem::remove(file);
}

// A new processor can get the number of a removed one. An open color window of the removed one writes nothing into it.
TEST(ParticleStackInspector, AColorWindowDoesNotWriteIntoAnotherProcessorWithTheSameNumber)
{
    RegisterParticleStackInspector();
    RegisterWindProcessor<ParticleStackInspectorTestTypes::WideParameters>("test.wide", "Test Wide");
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_particle_stack_color_number")};
    const auto file = folder.Path() / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary)
        << R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        << R"({"type":"emitRate","id":2,"stage":"emission"},)"
        << R"({"type":"property","id":3,"label":"Tint","stage":"birth","parameters":)"
        << R"({"target":"color","operation":"set","value":[{"mode":"constant","value":0.55},)"
        << R"({"mode":"constant","value":0.55},{"mode":"constant","value":0.55},{"mode":"constant","value":1}]}}]}]})";
    ParticleStackAsset asset(GUID::Generate(), file);
    ASSERT_TRUE(asset.Load());

    Editor::UndoRedoService undo;
    UIElement root;
    std::optional<ColorPickerCallbacks> window;
    InspectorContext context{};
    context.Parent = &root;
    context.Object = &asset;
    context.Undo = &undo;
    context.OpenColorPickerWindow = [&window](std::uint32_t, float, ColorPickerCallbacks callbacks)
    { window = std::move(callbacks); };
    auto* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::ParticleStack);
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);
    Label* color = FindUnder<Label>(root, HasText, "(0.55, 0.55, 0.55) \xC2\xB7 Alpha 1.00");
    ASSERT_NE(color, nullptr);
    UIEvent press{};
    press.Id = kEventMouseDown;
    press.Button = 0;
    color->DispatchEvent(press);
    ASSERT_TRUE(window) << "control: the swatch opens the window";
    window->onValueChanging(0xFFFF0000u, 1.0f);
    ASSERT_NE(asset.Compiled()->Document.get(), asset.Document()) << "control: the window shows a preview";

    ParticleInspectors::ParticleStackEditor editor(asset, nullptr, &undo, {});
    editor.Commit("Remove Processor", [](StackDocument& document) { RemoveProcessor(document, 3); }, true);
    const ParticleProcessorInstance added = MakeProcessorInstance(*ParticleProcessorRegistry::Find("test.wide"));
    uint32 id = 0;
    std::string error;
    editor.Commit("Add Processor", [&](StackDocument& document) { AddProcessor(document, 1, added, id, error); }, true);
    ASSERT_EQ(id, 3u) << "control: the new processor has the number of the removed one";
    EXPECT_EQ(FindProcessor(*asset.Compiled()->Document, 3)->Parameters, added.Parameters)
        << "the preview of the removed processor writes into the new one";
    window->onApply(0xFFFF0000u, 1.0f);
    EXPECT_EQ(FindProcessor(*asset.Document(), 3)->Parameters, added.Parameters)
        << "Apply writes the color into another processor";
}

// The emitter inspector says why an emitter emits nothing: a reference no asset carries is missing,
// not loading forever.
TEST(ParticleStackInspector, AStackReferenceNoAssetCarriesIsMissing)
{
    AssetManager assets;
    EXPECT_EQ(ParticleInspectors::ResolveParticleStackReference(assets, GUID{}), ParticleInspectors::ParticleStackReference::Default);
    const GUID missing = GUID::Generate();
    EXPECT_EQ(ParticleInspectors::ResolveParticleStackReference(assets, missing), ParticleInspectors::ParticleStackReference::Missing);

    const GUID loaded = GUID::Generate();
    auto asset = std::make_shared<ParticleStackAsset>(loaded, "loaded.particlestack");
    const std::string json = R"({"version":1,"entryPhase":1,"lifetime":1,"phases":[{"id":1,"label":"Spawn","processors":[]}]})";
    ASSERT_TRUE(asset->LoadFromData(Vector<uint8>(json.begin(), json.end())));
    assets.RegisterLoadedAsset(loaded, asset);
    EXPECT_EQ(ParticleInspectors::ResolveParticleStackReference(assets, loaded), ParticleInspectors::ParticleStackReference::Loaded);

    const GUID other = GUID::Generate();
    assets.RegisterLoadedAsset(other, std::make_shared<BinaryAsset>(other, "other.bin", AssetType::Unknown));
    EXPECT_EQ(ParticleInspectors::ResolveParticleStackReference(assets, other),
              ParticleInspectors::ParticleStackReference::NotAStack)
        << "a loaded asset of another type is not a stack still loading";
}

// An undo entry outlives the stack object it edited: the asset manager may release it and load the
// file again as a new object. Undo restores the file and reloads the object loaded now.
TEST(ParticleStackInspector, AnUndoOutlivesTheStackObjectItEdited)
{
    RegisterWindProcessor();
    const char* source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"test.wind","id":3,"label":"Gust","stage":"update","parameters":{"strength":2.5}}]}]})";
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_stack_undo.particlestack";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << source;
    }
    AssetManager assets;
    const GUID guid = GUID::Generate();
    auto edited = std::make_shared<ParticleStackAsset>(guid, file);
    ASSERT_TRUE(edited->Load());
    assets.RegisterLoadedAsset(guid, edited);

    Editor::UndoRedoService undo;
    {
        ParticleInspectors::ParticleStackEditor editor(*edited, &assets, &undo, {});
        editor.Commit("Set Gust", SetGustToFour, false);
    }
    ASSERT_FLOAT_EQ(StoredStrength(file), 4.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    assets.UnregisterLoadedAsset(guid);
    edited.reset();
    auto reloaded = std::make_shared<ParticleStackAsset>(guid, file);
    ASSERT_TRUE(reloaded->Load());
    assets.RegisterLoadedAsset(guid, reloaded);

    undo.Undo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 2.5f);
    EXPECT_FLOAT_EQ(FindProcessor(*reloaded->Document(), 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength,
                    2.5f);
    std::filesystem::remove(file);
}

// An edit saves the stack by a new file in place of the old one and never writes into the old file, so a save that
// fails keeps the stack whole. A hard link to the old file keeps its bytes.
TEST(ParticleStackInspector, AnEditReplacesTheStackFileAndDoesNotWriteIntoIt)
{
    RegisterWindProcessor();
    const std::string source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"test.wind","id":3,"label":"Gust","stage":"update","parameters":{"strength":2.5}}]}]})";
    const auto folder = std::filesystem::temp_directory_path() / "ge_particle_stack_replace";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const auto file = folder / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary) << source;
    std::filesystem::create_hard_link(file, folder / "Sparks.link");
    AssetManager assets;
    const GUID guid = GUID::Generate();
    auto edited = std::make_shared<ParticleStackAsset>(guid, file);
    ASSERT_TRUE(edited->Load());
    assets.RegisterLoadedAsset(guid, edited);

    {
        ParticleInspectors::ParticleStackEditor editor(*edited, &assets, nullptr, {});
        editor.Commit("Set Gust", SetGustToFour, false);
    }
    EXPECT_FLOAT_EQ(StoredStrength(file), 4.0f);
    EXPECT_EQ(ReadFile(folder / "Sparks.link"), source);
    assets.UnregisterLoadedAsset(guid);
    std::filesystem::remove_all(folder, ec);
}

// A color picker or a list of the rows holds the editor after another selection, and the stack is unloaded then.
TEST(ParticleStackInspector, AnEditorKeepsItsStackInMemory)
{
    AssetManager assets;
    const GUID guid = GUID::Generate();
    auto edited = std::make_shared<ParticleStackAsset>(guid, "Sparks.particlestack");
    assets.RegisterLoadedAsset(guid, edited);
    const WeakPtr<ParticleStackAsset> alive = edited;
    {
        const ParticleInspectors::ParticleStackEditor editor(*edited, &assets, nullptr, {});
        edited.reset();
        assets.UnregisterLoadedAsset(guid);
        EXPECT_FALSE(alive.expired());
    }
    EXPECT_TRUE(alive.expired());
}

// An undo writes the stack as it was by a new file in place of the edited one and never writes into the edited
// file, so an undo that fails keeps the stack whole. A hard link to the edited file keeps its bytes.
TEST(ParticleStackInspector, AnUndoReplacesTheStackFileAndDoesNotWriteIntoIt)
{
    RegisterWindProcessor();
    const char* source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"test.wind","id":3,"label":"Gust","stage":"update","parameters":{"strength":2.5}}]}]})";
    const auto folder = std::filesystem::temp_directory_path() / "ge_particle_stack_undo_replace";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const auto file = folder / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary) << source;
    AssetManager assets;
    const GUID guid = GUID::Generate();
    auto edited = std::make_shared<ParticleStackAsset>(guid, file);
    ASSERT_TRUE(edited->Load());
    assets.RegisterLoadedAsset(guid, edited);
    Editor::UndoRedoService undo;
    {
        ParticleInspectors::ParticleStackEditor editor(*edited, &assets, &undo, {});
        editor.Commit("Set Gust", SetGustToFour, false);
    }
    const std::string editedBytes = ReadFile(file);
    std::filesystem::create_hard_link(file, folder / "Sparks.link");

    undo.Undo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 2.5f);
    EXPECT_EQ(ReadFile(folder / "Sparks.link"), editedBytes);

    // A pull changes the file after the undo: neither Redo nor an edit of the old stack writes over it.
    const std::string pulled = ReadFile(file) + "\n";
    std::ofstream(file, std::ios::binary) << pulled;
    ParticleInspectors::ParticleStackEditor(*edited, &assets, &undo, {}).Commit("Set Gust", SetGustToFour, false);
    EXPECT_EQ(ReadFile(file), pulled) << "the edit wrote over the pull";
    EXPECT_FLOAT_EQ(StoredStrength(file), 2.5f);
    ASSERT_EQ(edited->Reload(), ReloadOutcome::Reloaded);
    undo.Redo();
    EXPECT_EQ(ReadFile(file), pulled) << "Redo wrote over the pull";
    assets.UnregisterLoadedAsset(guid);
    std::filesystem::remove_all(folder, ec);
}

// An edit whose save fails keeps the file and the loaded stack as they were, takes no undo step, and says so once in
// the Editor with the file and the fix.
TEST(ParticleStackInspector, AnEditThatCannotBeSavedIsNotKeptAndSaysSo)
{
    RegisterWindProcessor();
    const std::string source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"test.wind","id":3,"label":"Gust","stage":"update","parameters":{"strength":2.5}}]}]})";
    const auto folder = std::filesystem::temp_directory_path() / "ge_particle_stack_refused";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const auto file = folder / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary) << source;
    AssetManager assets;
    const GUID guid = GUID::Generate();
    auto edited = std::make_shared<ParticleStackAsset>(guid, file);
    ASSERT_TRUE(edited->Load());
    assets.RegisterLoadedAsset(guid, edited);
    Editor::UndoRedoService undo;
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(file);
        ParticleInspectors::ParticleStackEditor editor(*edited, &assets, &undo, {});
        editor.Commit("Set Gust", SetGustToFour, false);
    }
    Editor::NoteSourceAssetSaved(file);

    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(ReadFile(file), source);
    EXPECT_FLOAT_EQ(FindProcessor(*edited->Document(), 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength,
                    2.5f);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Particle Stack: cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find("Make the file writable"), std::string::npos) << notice;
    assets.UnregisterLoadedAsset(guid);
    std::filesystem::remove_all(folder, ec);
}

// A Flags parameter (the event processor's Inherit) is one MaskField row: a click on an option turns that
// one flag on, keeps the others, and saves the stack file as one undo step.
TEST(ParticleStackInspector, AFlagsRowIsOneMaskFieldAndAClickSetsOneFlag)
{
    RegisterParticleStackInspector();
    const char* source =
        R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitRate","id":2,"stage":"emission"},)"
        R"({"type":"event","id":3,"label":"Burst","stage":"event","parameters":{"action":"emit","inherit":["velocity"]}}]}]})";
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_stack_flags.particlestack";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << source;
    }
    auto asset = std::make_shared<ParticleStackAsset>(GUID::Generate(), file);
    ASSERT_TRUE(asset->Load()) << asset->Diagnostics().front().Message;

    Editor::UndoRedoService undo;
    UIElement root;
    InspectorContext context{};
    context.Parent = &root;
    context.Object = asset.get();
    context.Undo = &undo;
    auto* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::ParticleStack);
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);

    Foldout* section = FindUnder<Foldout>(root, HasTitle, "Event \xC2\xB7 Burst");
    ASSERT_NE(section, nullptr);
    MaskField* inherit = RowMask(*section, "Inherit");
    ASSERT_NE(inherit, nullptr) << "the Inherit flags are one MaskField row";
    EXPECT_EQ(MaskFieldAccess::Summary(*inherit), "Velocity");

    MaskFieldAccess::OpenPopup(*inherit);
    ASSERT_EQ(MaskFieldAccess::OptionRows(*inherit).size(), 5u);
    // Color, not Size: Velocity and Size together are the default, which the file leaves out.
    Checkbox* color = MaskFieldAccess::OptionRows(*inherit)[2];
    ASSERT_EQ(color->GetText(), "Color");
    UILayoutAccess::SetLastLayoutRect(*color, 0.0f, 0.0f, 100.0f, 20.0f);
    UIEvent press{};
    press.Id = kEventMouseDown;
    press.X = 5.0f;
    press.Y = 5.0f;
    press.Target = color;
    press.CurrentTarget = color;
    color->DispatchEvent(press);
    UIEvent release = press;
    release.Id = kEventMouseUp;
    color->DispatchEvent(release);

    const std::string stored = ReadFile(file);
    EXPECT_NE(stored.find("\"velocity\""), std::string::npos) << stored;
    EXPECT_NE(stored.find("\"color\""), std::string::npos) << stored;
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    std::filesystem::remove(file);
}

TEST(ParticleStackInspector, EachParameterGestureIsItsOwnUndoStep)
{
    RegisterWindProcessor();
    const auto file = std::filesystem::temp_directory_path() / "ge_particle_stack_gestures.particlestack";
    {
        std::ofstream output(file);
        output << R"({"version":1,"entryPhase":1,"lifetime":2,"phases":[{"id":1,"label":"Spawn","processors":[)"
                  R"({"type":"emitRate","id":2,"stage":"emission"},)"
                  R"({"type":"test.wind","id":3,"stage":"update","parameters":{"strength":2.5}}]}]})";
    }
    ParticleStackAsset asset(GUID::Generate(), file);
    ASSERT_TRUE(asset.Load());
    Editor::UndoRedoService undo;
    ParticleInspectors::ParticleStackEditor editor(asset, nullptr, &undo, {});
    editor.Preview("Set Gust", SetGustToFour);
    editor.Commit("Set Gust", SetGustToFour, false);
    const auto setGustToSix = [](StackDocument& document)
    {
        FindProcessor(document, 3)->Params<ParticleStackInspectorTestTypes::WindParameters>().Strength = 6.0f;
    };
    editor.Preview("Set Gust", setGustToSix);
    editor.Commit("Set Gust", setGustToSix, false);
    EXPECT_EQ(undo.GetHistoryNodes().size(), 2u);
    EXPECT_EQ(undo.GetUndoCount(), 2u);
    undo.Undo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 4.0f);
    undo.Undo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 2.5f);
    undo.Redo();
    EXPECT_FLOAT_EQ(StoredStrength(file), 4.0f);
    std::filesystem::remove(file);
}
