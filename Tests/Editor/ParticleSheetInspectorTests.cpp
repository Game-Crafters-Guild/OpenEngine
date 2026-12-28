// The Particle Sheet's asset inspector: its rows, and an edit that rewrites the file as one undo step.

#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"
#include "InspectorRegistry.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "FileSystem/SharedFileRead.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include "InspectorLayoutFixture.h"
#include "LogCapture.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using EditorTesting::FindFirst;
using EditorTesting::FindLabel;
using EditorTesting::FindLabelRow;

namespace
{
class ParticleSheetInspectorTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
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
        ParticleInspectors::RegisterParticleSheetInspector();
    }

    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(
            TestUtils::MakeUniqueTempDirectory("ge_particle_sheet_inspector"));
        m_Path = m_TempDir->Path() / "Smoke.particlesheet";
        m_LightMapB = m_TempDir->Path() / "Smoke_neg.png";
        const GUID lightMapA = RegisterTexture(m_TempDir->Path() / "Smoke_pos.png");
        const GUID lightMapB = RegisterTexture(m_LightMapB);
        std::ofstream(m_Path, std::ios::binary)
            << R"({"source":"Imported","contrast":1,"imported":{"lightMapA":")" << lightMapA.ToString()
            << R"(","lightMapB":")" << lightMapB.ToString()
            << R"(","packing":"SignedAxes","columns":4,"rows":4,"frameCount":0}})";
        AssetMetadata metadata{};
        metadata.Guid = GUID::Generate();
        metadata.Type = AssetType::ParticleSheet;
        metadata.Name = "Smoke";
        metadata.Extension = ".particlesheet";
        metadata.Path = m_Path;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        ASSERT_TRUE(assets.GetRegistry().RegisterAssetMetadata(metadata));
        m_Guid = metadata.Guid;
        m_Sheet = std::make_shared<Particles::ParticleSheetAsset>(metadata.Guid, m_Path);
        ASSERT_TRUE(m_Sheet->Load());
        assets.RegisterLoadedAsset(metadata.Guid, m_Sheet);
    }

    void TearDown() override
    {
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        registry.UnregisterAsset(m_Guid);
        for (const GUID& texture : m_Textures)
            registry.UnregisterAsset(texture);
        m_TempDir.reset();
    }

    // A texture record for a file written at `path`.
    GUID RegisterTexture(const std::filesystem::path& path)
    {
        std::ofstream(path, std::ios::binary) << "png";
        AssetMetadata metadata{};
        metadata.Guid = GUID::Generate();
        metadata.Type = AssetType::Texture;
        metadata.Name = path.stem().string();
        metadata.Extension = ".png";
        metadata.Path = path;
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(metadata));
        m_Textures.push_back(metadata.Guid);
        return metadata.Guid;
    }

    UIElement& Build()
    {
        m_Parent = std::make_unique<UIElement>("div");
        InspectorContext context{};
        context.Parent = m_Parent.get();
        context.Object = m_Sheet.get();
        context.Undo = &m_Undo;
        context.RequestInspectorRefresh = [this]() { ++m_Refreshes; };
        const InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::ParticleSheet);
        EXPECT_NE(inspector, nullptr);
        if (inspector)
            (*inspector)(context);
        return *m_Parent;
    }

    // The packing the file on disk holds.
    Particles::ParticleSheetPacking PackingOnDisk() const
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(m_Path, text));
        Particles::ParticleSheetDocument document;
        std::string error;
        EXPECT_TRUE(Particles::ParseParticleSheet(text, document, error)) << error;
        return document.Imported.Packing;
    }

    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
    std::filesystem::path m_Path;
    std::filesystem::path m_LightMapB;
    std::vector<GUID> m_Textures;
    GUID m_Guid;
    std::shared_ptr<Particles::ParticleSheetAsset> m_Sheet;
    Editor::UndoRedoService m_Undo;
    std::unique_ptr<UIElement> m_Parent;
    int m_Refreshes = 0;
};
} // namespace

// Edits that cannot write the sheet's file leave the file and the loaded sheet as they were, log the file and the fix
// for each edit, and show them once in the Editor.
TEST_F(ParticleSheetInspectorTest, ARunOfRefusedWritesSaysSoOnceInTheEditor)
{
    constexpr auto kAllWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                               std::filesystem::perms::others_write;
    UIElement& inspector = Build();
    Dropdown* channels = FindFirst<Dropdown>(*FindLabelRow(inspector, "Light Map Channels"));
    ASSERT_NE(channels, nullptr);
    // Windows makes a file read-only only when every write bit goes.
    std::filesystem::permissions(m_Path, kAllWrite, std::filesystem::perm_options::remove);
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
        channels->SetSelectedIndex(2);
        channels->SetSelectedIndex(1);
        Logger::Log::Flush();
    }
    std::filesystem::permissions(m_Path, kAllWrite, std::filesystem::perm_options::add);
    Editor::NoteSourceAssetSaved(m_Path);
    EXPECT_EQ(PackingOnDisk(), Particles::ParticleSheetPacking::SignedAxes);
    EXPECT_EQ(m_Sheet->Document()->Imported.Packing, Particles::ParticleSheetPacking::SignedAxes);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot write"), 2u);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Make the file writable"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
}

// An edit puts a new file in place of the sheet's file and never writes into the old one, so a write that fails keeps
// the old sheet whole. A hard link to the old file keeps its bytes.
TEST_F(ParticleSheetInspectorTest, AnEditReplacesTheSheetFileAndDoesNotWriteIntoIt)
{
    UIElement& inspector = Build();
    Dropdown* channels = FindFirst<Dropdown>(*FindLabelRow(inspector, "Light Map Channels"));
    ASSERT_NE(channels, nullptr);
    String old;
    ASSERT_TRUE(ReadFileTextShared(m_Path, old));
    const std::filesystem::path link = m_TempDir->Path() / "Smoke.link";
    std::filesystem::create_hard_link(m_Path, link);
    channels->SetSelectedIndex(2);
    EXPECT_NE(PackingOnDisk(), Particles::ParticleSheetPacking::SignedAxes);
    String linked;
    ASSERT_TRUE(ReadFileTextShared(link, linked));
    EXPECT_EQ(std::string(linked), std::string(old));
}

// A merge leaves its conflict markers in the file, and the editor reloads it. Emitters keep the last good sheet. Neither
// an edit nor Undo writes over the merge.
TEST_F(ParticleSheetInspectorTest, AnEditAndAnUndoAfterAFailedReloadKeepTheFile)
{
    UIElement& inspector = Build();
    Dropdown* channels = FindFirst<Dropdown>(*FindLabelRow(inspector, "Light Map Channels"));
    ASSERT_NE(channels, nullptr);
    channels->SetSelectedIndex(2);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    String text;
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    const std::string merged = "<<<<<<< HEAD\n" + std::string(text);
    std::ofstream(m_Path, std::ios::binary) << merged;
    ASSERT_EQ(m_Sheet->Reload(), ReloadOutcome::Failed);
    ASSERT_NE(m_Sheet->Document(), nullptr) << "control: the last good sheet stays";
    EXPECT_TRUE(m_Sheet->KeptAfterRefusal());

    channels->SetSelectedIndex(1);
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    EXPECT_EQ(std::string(text), merged) << "the edit wrote over the merge";
    m_Undo.Undo();
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    EXPECT_EQ(std::string(text), merged) << "Undo wrote over the merge";

    ASSERT_FALSE(m_Sheet->Load()) << "control: a load of the merge takes the content and leaves the state Failed";
    const std::string pulled = merged.substr(merged.find('\n') + 1) + "\n";
    std::ofstream(m_Path, std::ios::binary) << pulled;
    ASSERT_EQ(m_Sheet->Reload(), ReloadOutcome::Reloaded);
    m_Undo.Redo();
    m_Undo.Undo();
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    EXPECT_EQ(std::string(text), pulled) << "Undo wrote over a pull that loads";
    channels->SetSelectedIndex(0);
    EXPECT_EQ(PackingOnDisk(), Particles::ParticleSheetPacking::SignedAxes) << "the repaired sheet cannot be edited";
}

// A pull changes the sheet after an edit. The undo of the edit keeps the pulled sheet.
TEST_F(ParticleSheetInspectorTest, AnUndoKeepsAPulledSheet)
{
    UIElement& inspector = Build();
    Dropdown* channels = FindFirst<Dropdown>(*FindLabelRow(inspector, "Light Map Channels"));
    ASSERT_NE(channels, nullptr);
    channels->SetSelectedIndex(2);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    String text;
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    std::string pulled(text);
    const std::string contrast = "\"contrast\": 1";
    ASSERT_NE(pulled.find(contrast), std::string::npos) << pulled;
    pulled.replace(pulled.find(contrast), contrast.size(), "\"contrast\": 2");
    std::ofstream(m_Path, std::ios::binary) << pulled;
    ASSERT_EQ(m_Sheet->Reload(), ReloadOutcome::Reloaded);

    EXPECT_FALSE(m_Undo.Undo());
    ASSERT_TRUE(ReadFileTextShared(m_Path, text));
    EXPECT_EQ(std::string(text), pulled) << "Undo wrote over the pulled sheet";
    EXPECT_FLOAT_EQ(m_Sheet->Document()->Contrast, 2.0f);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
}

// The Light Map Channels list shows each layout by the name that the create and detection messages use, with the
// channels in words under it, and the light map rows say what each map holds in the sheet's layout.
TEST_F(ParticleSheetInspectorTest, TheChannelsListNamesEachLayoutAsTheMessagesDo)
{
    UIElement& inspector = Build();
    UIElement* channelsRow = FindLabelRow(inspector, "Light Map Channels");
    ASSERT_NE(channelsRow, nullptr);
    Dropdown* channels = FindFirst<Dropdown>(*channelsRow);
    ASSERT_NE(channels, nullptr);
    EXPECT_EQ(channels->GetSelectedLabel(),
              Particles::ParticleSheetPackingLabel(Particles::ParticleSheetPacking::SignedAxes));
    const Label* lightMapA = FindLabel(inspector, "Light Map A");
    ASSERT_NE(lightMapA, nullptr);
    EXPECT_NE(lightMapA->GetTooltip().find("from the right, the top and the front"), std::string::npos)
        << lightMapA->GetTooltip();

    channels->SetSelectedIndex(1);
    UIElement& rebuilt = Build();
    channels = FindFirst<Dropdown>(*FindLabelRow(rebuilt, "Light Map Channels"));
    EXPECT_EQ(channels->GetSelectedLabel(),
              Particles::ParticleSheetPackingLabel(Particles::ParticleSheetPacking::RightTopBackRgba));
}

// The empty Color Texture row says where the particle's shape comes from: the material's texture for a layout without
// opacity, Light Map A's opacity for Right Top Back RGBA.
TEST_F(ParticleSheetInspectorTest, TheEmptyColorTextureSaysWhereTheShapeComesFrom)
{
    EXPECT_NE(FindLabel(Build(), "None: material texture"), nullptr);
    UIElement* packingRow = FindLabelRow(*m_Parent, "Light Map Channels");
    ASSERT_NE(packingRow, nullptr);
    Dropdown* packing = FindFirst<Dropdown>(*packingRow);
    ASSERT_NE(packing, nullptr);
    packing->SetSelectedIndex(1);
    ASSERT_EQ(m_Sheet->Document()->Imported.Packing, Particles::ParticleSheetPacking::RightTopBackRgba);
    EXPECT_NE(FindLabel(Build(), "None: Map A's opacity"), nullptr);
}

// A sheet whose light map file is gone names that map and its texture in one notice, and the map's row shows it as
// missing; a sheet whose light maps are there shows no notice.
TEST_F(ParticleSheetInspectorTest, ASheetWithAMissingLightMapSaysSo)
{
    EXPECT_EQ(FindFirst<EditorUI::InspectorNotice>(Build()), nullptr) << "the light maps are registered textures";
    std::filesystem::remove(m_LightMapB);
    UIElement& inspector = Build();
    auto* notice = FindFirst<EditorUI::InspectorNotice>(inspector);
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-information"));
    const auto* text = dynamic_cast<const Label*>(InspectorLayoutTesting::FindByClass(notice, "inspector-notice-text"));
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText(), "Light Map B (Smoke_neg) is missing. Pick a light map for Light Map B.");
    EXPECT_NE(FindLabel(inspector, "Missing: Smoke_neg"), nullptr) << "the row keeps the old name";
}

// Every field of the sheet has a row. A pick in the Light Map Channels list rewrites the file as one undo step, the
// loaded sheet takes it, and an undo writes the old file back. An edit after the undo starts from the sheet as it is.
TEST_F(ParticleSheetInspectorTest, AChannelsPickRewritesTheSheetAsOneUndoStep)
{
    UIElement& inspector = Build();
    for (const char* row : {"Color Texture", "Light Map A", "Light Map B", "Light Map Channels", "Contrast", "Columns",
                            "Rows", "Frame Count"})
        EXPECT_NE(FindLabel(inspector, row), nullptr) << "no row named " << row;
    UIElement* packingRow = FindLabelRow(inspector, "Light Map Channels");
    ASSERT_NE(packingRow, nullptr);
    Dropdown* packing = FindFirst<Dropdown>(*packingRow);
    ASSERT_NE(packing, nullptr);
    EXPECT_EQ(packing->GetValue(), "SignedAxes");

    const size_t steps = m_Undo.GetUndoCount();
    packing->SetSelectedIndex(2);
    EXPECT_EQ(PackingOnDisk(), Particles::ParticleSheetPacking::TopLeftRightBottomBackFront);
    ASSERT_NE(m_Sheet->Document(), nullptr);
    EXPECT_EQ(m_Sheet->Document()->Imported.Packing, Particles::ParticleSheetPacking::TopLeftRightBottomBackFront);
    EXPECT_EQ(m_Undo.GetUndoCount(), steps + 1);
    EXPECT_EQ(m_Refreshes, 1);

    m_Undo.Undo();
    EXPECT_EQ(PackingOnDisk(), Particles::ParticleSheetPacking::SignedAxes);
    EXPECT_EQ(m_Sheet->Document()->Imported.Packing, Particles::ParticleSheetPacking::SignedAxes);

    UIElement* columnsRow = FindLabelRow(inspector, "Columns");
    ASSERT_NE(columnsRow, nullptr);
    IntField* columns = FindFirst<IntField>(*columnsRow);
    ASSERT_NE(columns, nullptr);
    columns->SetValue(8);
    columns->NotifyValueChanged();
    EXPECT_EQ(m_Sheet->Document()->Imported.Columns, 8u);
    EXPECT_EQ(PackingOnDisk(), Particles::ParticleSheetPacking::SignedAxes) << "the edit wrote the undone pick back";
}
