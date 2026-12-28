#include "AssetCore/AssetSave.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/LensFlareSourceInspector.h"
#include "Scene/SceneDocumentManager.h"

#include "FileSystem/SharedFileRead.h"
#include "Assets/LensFlareDefinitionAsset.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Scripting/ScriptsConfig.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedUnreadableFile.h"
#include "TestTempDir.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{
constexpr std::uint32_t kRed = 0xFFFF0000u;
constexpr std::uint32_t kGreen = 0xFF00FF00u;
constexpr std::uint32_t kBlue = 0xFF0000FFu;
constexpr float kIntensity = 3.0f;

enum class TintRow
{
    Global,
    Element
};

using EditorTesting::FindLabel;

Label* FindColorValue(UIElement& row)
{
    for (const auto& field : row.GetChildren())
        if (field->HasClass("inspector-field"))
            for (const auto& control : field->GetChildren())
                if (auto* label = dynamic_cast<Label*>(control.get()); label && label->HasClass("inspector-text"))
                    return label;
    return nullptr;
}

class LensFlareColorPickerTests : public ::testing::TestWithParam<TintRow>
{
protected:
    static void SetUpTestSuite()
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

    void SetUp() override
    {
        m_Flare.EditElements().emplace_back();
        ASSERT_EQ(m_Flare.Save(), SaveAnswer::Saved);
        ASSERT_TRUE(m_Flare.Load());
        m_Opened = ReadFile();
        m_Scene.SetWorld(&m_World);
        m_Scene.SetUndoRedoService(&m_Undo);
        m_Scene.MarkClean();
        RegisterLensFlareSourceInspector();
        BuildInspector(true);
    }

    void TearDown() override
    {
        m_Callbacks.reset();
        std::filesystem::permissions(m_Flare.GetPath(), std::filesystem::perms::owner_all);
    }

    void BuildInspector(bool withUndo)
    {
        m_Root.RemoveAllChildren();
        InspectorContext context{};
        context.Parent = &m_Root;
        context.Object = &m_Flare;
        context.Undo = withUndo ? &m_Undo : nullptr;
        context.RequestInspectorRefresh = [this] { ++m_RefreshRequests; };
        context.OpenColorPickerWindow = [this](std::uint32_t argb, float intensity, ColorPickerCallbacks callbacks)
        {
            m_OpenedArgb = argb;
            m_OpenedIntensity = intensity;
            m_Callbacks = std::move(callbacks);
        };
        InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::LensFlareDefinition);
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    void OpenPicker(std::uint32_t expectedArgb = 0xFFFFFFFFu, float expectedIntensity = 1.0f)
    {
        Label* name = FindLabel(m_Root, GetParam() == TintRow::Global ? "Global Tint" : "Tint");
        ASSERT_NE(name, nullptr);
        UIElement* row = InspectorUI::RowOfControl(name);
        ASSERT_NE(row, nullptr);
        Label* value = FindColorValue(*row);
        ASSERT_NE(value, nullptr);
        UIEvent press{};
        press.Id = kEventMouseDown;
        press.Button = 0;
        value->DispatchEvent(press);
        ASSERT_TRUE(m_Callbacks);
        EXPECT_EQ(m_OpenedArgb, expectedArgb);
        EXPECT_FLOAT_EQ(m_OpenedIntensity, expectedIntensity);
    }

    LensFlare::Color ColorOf(const LensFlareDefinitionAsset& asset) const
    {
        return GetParam() == TintRow::Global ? asset.GetGlobals().GlobalTint : asset.GetElements().at(0).Tint;
    }

    void ExpectColor(float red, float green, float blue, bool disk = false)
    {
        LensFlare::Color color;
        if (disk)
        {
            LensFlareDefinitionAsset stored(GUID::Null(), m_Flare.GetPath());
            ASSERT_TRUE(stored.Load());
            color = ColorOf(stored);
        }
        else
            color = ColorOf(m_Flare);
        EXPECT_FLOAT_EQ(color.R, red);
        EXPECT_FLOAT_EQ(color.G, green);
        EXPECT_FLOAT_EQ(color.B, blue);
        EXPECT_FLOAT_EQ(color.A, 1.0f);
    }

    void SaveScene()
    {
        ASSERT_TRUE(m_Scene.SaveAs(m_Directory.Path() / "Picker.scene"));
        EXPECT_FALSE(m_Undo.HasOpenInteractiveEdit());
        EXPECT_FALSE(m_Scene.IsDirty());
    }

    static void SendMouse(UIElement& element, EventId id)
    {
        UIEvent event{};
        event.Id = id;
        event.Button = 0;
        element.DispatchEvent(event);
    }

    // Another program writes the flare with a brightness of 2.5, and the editor reads it. Returns the text of the file.
    std::string PullAndReload()
    {
        LensFlareDefinitionAsset other(GUID::Null(), m_Flare.GetPath());
        EXPECT_TRUE(other.Load());
        other.EditGlobals().GlobalBrightness = 2.5f;
        EXPECT_EQ(other.Save(), SaveAnswer::Saved);
        std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary | std::ios::app) << "\n";
        EXPECT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
        return ReadFile();
    }

    std::string ReadFile() const
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(m_Flare.GetPath(), text));
        return text;
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("LensFlareColorPickerTests")};
    LensFlareDefinitionAsset m_Flare{GUID::Null(), m_Directory.Path() / "Picker.lensflare"};
    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
    Editor::SceneDocumentManager m_Scene;
    UIElement m_Root;
    std::optional<ColorPickerCallbacks> m_Callbacks;
    std::size_t m_RefreshRequests = 0;
    // The file at the start of the test.
    std::string m_Opened;
    std::uint32_t m_OpenedArgb = 0;
    float m_OpenedIntensity = 0.0f;
};

TEST_P(LensFlareColorPickerTests, ApplyResumesAfterRepeatedSceneSavesAndInspectorRebuild)
{
    OpenPicker();
    const std::string original = ReadFile();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    ExpectColor(kIntensity, 0.0f, 0.0f);
    SaveScene();
    EXPECT_EQ(ReadFile(), original);
    m_Callbacks->onValueChanging(kGreen, kIntensity);
    SaveScene();
    BuildInspector(true);
    m_Callbacks->onApply(kBlue, kIntensity);
    ExpectColor(0.0f, 0.0f, kIntensity, true);
    m_Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_EQ(ReadFile(), original);
    m_Undo.Redo();
    ExpectColor(0.0f, 0.0f, kIntensity);
    ExpectColor(0.0f, 0.0f, kIntensity, true);
}

TEST_P(LensFlareColorPickerTests, CancelAfterSceneSaveRestoresThePersistedColor)
{
    OpenPicker();
    const std::string original = ReadFile();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    SaveScene();
    m_Callbacks->onCancel();
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_EQ(ReadFile(), original);
    EXPECT_FALSE(m_Undo.CanUndo());
}

TEST_P(LensFlareColorPickerTests, CancelAfterResumedPreviewPreservesLaterDiskFields)
{
    OpenPicker();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    SaveScene();
    LensFlareDefinitionAsset otherEditor(GUID::Null(), m_Flare.GetPath());
    ASSERT_TRUE(otherEditor.Load());
    otherEditor.EditGlobals().GlobalBrightness = 2.5f;
    ASSERT_EQ(otherEditor.Save(), SaveAnswer::Saved);
    const std::string saved = ReadFile();
    m_Callbacks->onValueChanging(kGreen, kIntensity);
    m_Callbacks->onCancel();
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 2.5f);
    EXPECT_EQ(ReadFile(), saved);
}

TEST_P(LensFlareColorPickerTests, ApplyWorksAfterSavingAnUnchangedOpenPicker)
{
    OpenPicker();
    SaveScene();
    m_Callbacks->onApply(kGreen, kIntensity);
    m_Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
    m_Undo.Redo();
    ExpectColor(0.0f, kIntensity, 0.0f, true);
}

TEST_P(LensFlareColorPickerTests, CancelWithoutHistoryRestoresOnlyTheOpeningColor)
{
    BuildInspector(false);
    OpenPicker();
    const std::string original = ReadFile();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    m_Flare.EditGlobals().GlobalBrightness = 2.5f;
    m_Callbacks->onCancel();
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 2.5f);
    EXPECT_EQ(ReadFile(), original);
}

TEST_P(LensFlareColorPickerTests, ApplyWithoutHistoryPersistsThePreview)
{
    BuildInspector(false);
    OpenPicker();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    m_Callbacks->onApply(kBlue, kIntensity);
    ExpectColor(0.0f, 0.0f, kIntensity, true);
    EXPECT_FALSE(m_Undo.CanUndo());
}

TEST_P(LensFlareColorPickerTests, CancelingAnUnchangedReopenedPickerPreservesThePreviousApply)
{
    OpenPicker();
    m_Callbacks->onApply(kRed, kIntensity);
    BuildInspector(true);
    OpenPicker(kRed, kIntensity);
    m_Callbacks->onCancel();
    ExpectColor(kIntensity, 0.0f, 0.0f);
    ExpectColor(kIntensity, 0.0f, 0.0f, true);
    m_Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f);
    m_Undo.Redo();
    ExpectColor(kIntensity, 0.0f, 0.0f, true);
}

#if defined(_WIN32)
TEST_P(LensFlareColorPickerTests, RefusedFileSaveRestoresThePersistedColorWithoutHistory)
{
    OpenPicker();
    const std::string original = ReadFile();
    m_Callbacks->onValueChanging(kRed, kIntensity);
    std::filesystem::permissions(m_Flare.GetPath(), std::filesystem::perms::owner_read);
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    m_Callbacks->onApply(kBlue, kIntensity);
    Editor::NoteSourceAssetSaved(m_Flare.GetPath());
    ExpectColor(1.0f, 1.0f, 1.0f);
    EXPECT_EQ(ReadFile(), original);
    EXPECT_FALSE(m_Undo.CanUndo());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Lens Flare: cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find("Make the file writable"), std::string::npos) << notice;
}
#endif

// A merge leaves its conflict markers in the file, and the editor reloads it while the color window is open. Neither
// the pick nor Undo writes over the merge.
TEST_P(LensFlareColorPickerTests, APickAndAnUndoAfterAFailedReloadKeepTheFile)
{
    OpenPicker();
    m_Callbacks->onApply(kBlue, kIntensity);
    const std::string merged = "<<<<<<< HEAD\n" + ReadFile();
    std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << merged;
    ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Failed);
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    m_Callbacks->onApply(kRed, kIntensity);
    EXPECT_EQ(ReadFile(), merged);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u) << "the window closes, and nothing says why";
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("the file on disk does not load"), std::string::npos) << notice;
    m_Undo.Undo();
    EXPECT_EQ(ReadFile(), merged);

    const std::string pulled = merged.substr(merged.find('\n') + 1) + "\n";
    std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << pulled;
    ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
    m_Undo.Redo();
    m_Undo.Undo();
    EXPECT_EQ(ReadFile(), pulled) << "Undo wrote over a pull that loads";
}

// A pull changes the flare while its color window is open, and the editor reads it. The pick is a step of its own on
// the content of the pull, so its undo gives the pull back.
TEST_P(LensFlareColorPickerTests, AnUndoOfAPickKeepsAPullThatCameWhileTheWindowWasOpen)
{
    OpenPicker();
    const std::string pulled = PullAndReload();
    m_Callbacks->onApply(kRed, kIntensity);
    ExpectColor(kIntensity, 0.0f, 0.0f, true);
    EXPECT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 2.5f);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(ReadFile(), pulled);
}

// The same without a pick. Undo ends the open edit of the window, which is no step, and asks before it takes the pull
// away with the older step. The cancel of the window writes nothing.
TEST_P(LensFlareColorPickerTests, AnUndoAndACancelWhileTheWindowIsOpenKeepAPull)
{
    for (const bool isMerge : {false, true})
    {
        SCOPED_TRACE(isMerge ? "conflict markers" : "a file that loads");
        ASSERT_NO_FATAL_FAILURE(OpenPicker());
        m_Callbacks->onApply(kBlue, kIntensity);
        ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
        BuildInspector(true);
        ASSERT_NO_FATAL_FAILURE(OpenPicker(kBlue, kIntensity));
        const std::string own = ReadFile();
        const std::string pulled = isMerge ? "<<<<<<< HEAD\n" + own + ">>>>>>> theirs\n" : PullAndReload();
        if (isMerge)
        {
            std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << pulled;
            ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Failed);
        }

        EXPECT_FALSE(m_Undo.Undo());
        EXPECT_EQ(ReadFile(), pulled);
        EXPECT_EQ(m_Undo.GetUndoCount(), 1u) << "the pull became a step of the user, or the step is gone";
        ASSERT_TRUE(m_Undo.GetRefusal());
        EXPECT_EQ(m_Undo.GetRefusal()->AnywayLabel.empty(), isMerge);
        m_Callbacks->onCancel();
        EXPECT_EQ(ReadFile(), pulled);

        m_Undo.Clear();
        std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << m_Opened;
        ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
        BuildInspector(true);
    }
}

// A person hides an element by a press on its eye, and a pull comes before the release. The reload takes the change, so
// the end of the stroke saves nothing, also when the reload does not build the rows again.
TEST_P(LensFlareColorPickerTests, APaintOfTheEyesThatAPullTakesIsNotSaved)
{
    for (const bool areRowsKept : {false, true})
    {
        SCOPED_TRACE(areRowsKept ? "kept" : "built again");
        auto* eye = EditorTesting::FindFirst<InspectorDrag::DragPaintToggle>(m_Root);
        ASSERT_NE(eye, nullptr);
        SendMouse(*eye, kEventMouseDown);
        ASSERT_FALSE(m_Flare.GetElements().at(0).Visible) << "control: the stroke is open";
        const std::string pulled = PullAndReload();
        if (areRowsKept)
            SendMouse(*eye, kEventMouseUp);
        BuildInspector(true);
        EXPECT_EQ(ReadFile(), pulled) << "the end of the stroke wrote the file";
        EXPECT_TRUE(m_Flare.GetElements().at(0).Visible);
        EXPECT_FALSE(m_Undo.CanUndo());
    }
}

// A pull that the editor has not read refuses the save at the end of a stroke. After a release the inspector shows the
// file again. When the inspector itself goes in the middle of the stroke, the end must not ask for another one: that
// would build it inside its own removal.
TEST_P(LensFlareColorPickerTests, APaintThatIsNotSavedAsksForANewInspectorOnlyAfterARelease)
{
    enum class End
    {
        Release,
        BuildAgain,
        BuildAgainAfterTheReload,
    };
    for (const End end : {End::Release, End::BuildAgain, End::BuildAgainAfterTheReload})
    {
        SCOPED_TRACE(static_cast<int>(end));
        std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << m_Opened;
        ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
        BuildInspector(true);
        m_RefreshRequests = 0;
        auto* eye = EditorTesting::FindFirst<InspectorDrag::DragPaintToggle>(m_Root);
        ASSERT_NE(eye, nullptr);
        SendMouse(*eye, kEventMouseDown);
        const std::string pulled = m_Opened + "\n";
        std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << pulled;
        if (end == End::BuildAgainAfterTheReload)
            ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
        if (end == End::Release)
            SendMouse(*eye, kEventMouseUp);
        else
            BuildInspector(true);
        EXPECT_EQ(m_RefreshRequests, end == End::Release ? 1u : 0u);
        EXPECT_EQ(ReadFile(), pulled);
        EXPECT_TRUE(m_Flare.GetElements().at(0).Visible);
        EXPECT_FALSE(m_Undo.CanUndo());
    }
}

// The same for a number whose row stays over the reload: the drag goes on over the content of the pull, and its undo
// gives that back.
TEST_P(LensFlareColorPickerTests, AnUndoOfADragOverAPullGivesThePullBack)
{
    Label* name = FindLabel(m_Root, "Brightness");
    ASSERT_NE(name, nullptr);
    auto* brightness = EditorTesting::FindFirst<FloatField>(*InspectorUI::RowOfControl(name));
    ASSERT_NE(brightness, nullptr);
    brightness->SetValue(4.0f);
    brightness->NotifyValueChanging();
    const std::string pulled = PullAndReload();
    brightness->NotifyValueChanged();
    EXPECT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 4.0f);
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(ReadFile(), pulled);
}

// A person drags a number while a pull changes the file. The reload builds the inspector again, which ends the drag.
TEST_P(LensFlareColorPickerTests, ADragThatAPullEndsKeepsTheContentOfThePull)
{
    Label* name = FindLabel(m_Root, "Brightness");
    ASSERT_NE(name, nullptr);
    auto* brightness = EditorTesting::FindFirst<FloatField>(*InspectorUI::RowOfControl(name));
    ASSERT_NE(brightness, nullptr);
    brightness->SetValue(4.0f);
    brightness->NotifyValueChanging();
    ASSERT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 4.0f) << "control: the drag is open";

    const std::string pulled = ReadFile() + "\n";
    std::ofstream(m_Flare.GetPath().OnDisk(), std::ios::binary) << pulled;
    ASSERT_EQ(m_Flare.Reload(), ReloadOutcome::Reloaded);
    BuildInspector(true);
    EXPECT_EQ(ReadFile(), pulled) << "the end of the drag wrote the old file back";
    EXPECT_FLOAT_EQ(m_Flare.GetGlobals().GlobalBrightness, 1.0f);
    EXPECT_FALSE(m_Undo.CanUndo());
}

// Another program holds the file, so a click of a toggle is not saved and the flare keeps its value. The toggle must
// not show the clicked value: the next click would then set what the flare has already.
TEST_P(LensFlareColorPickerTests, AToggleThatIsNotSavedAsksForANewInspector)
{
    const auto click = [this]
    {
        Label* name = FindLabel(m_Root, "Never Cull");
        ASSERT_NE(name, nullptr);
        auto* neverCull = EditorTesting::FindFirst<Toggle>(*InspectorUI::RowOfControl(name));
        ASSERT_NE(neverCull, nullptr);
        neverCull->SetValue(true);
    };
    {
        const TestUtils::ScopedUnreadableFile held(m_Flare.GetPath());
        if (!held.Holds())
            GTEST_SKIP() << "This user can read each file.";
        ASSERT_NO_FATAL_FAILURE(click());
    }
    Editor::NoteSourceAssetSaved(m_Flare.GetPath());
    EXPECT_FALSE(m_Flare.GetGlobals().NeverCull);
    EXPECT_EQ(m_RefreshRequests, 1u);
    EXPECT_FALSE(m_Undo.CanUndo());

    BuildInspector(true);
    ASSERT_NO_FATAL_FAILURE(click());
    EXPECT_TRUE(m_Flare.GetGlobals().NeverCull);
    EXPECT_EQ(m_RefreshRequests, 1u) << "a saved click shows its value already";
}

// An undo writes the flare as it was by a new file in place of the edited one and never writes into the edited
// file, so an undo that fails keeps the flare whole. A hard link to the edited file keeps its bytes.
TEST_P(LensFlareColorPickerTests, AnUndoReplacesTheFlareFileAndDoesNotWriteIntoIt)
{
    OpenPicker();
    m_Callbacks->onApply(kBlue, kIntensity);
    const std::string edited = ReadFile();
    const std::filesystem::path link = m_Directory.Path() / "Picker.link";
    std::filesystem::create_hard_link(m_Flare.GetPath(), link);
    m_Undo.Undo();
    ExpectColor(1.0f, 1.0f, 1.0f, true);
    String linked;
    ASSERT_TRUE(ReadFileTextShared(link, linked));
    EXPECT_EQ(std::string(linked), edited);
}

// A save puts a new file in place of the flare's file and never writes into the old one, so a save that fails keeps
// the old flare whole. A hard link to the old file keeps its bytes.
TEST(LensFlareDefinitionAsset, ASaveReplacesTheFileAndDoesNotWriteIntoIt)
{
    TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("LensFlareSaveReplaces")};
    const std::filesystem::path file = directory.Path() / "Glow.lensflare";
    const std::filesystem::path link = directory.Path() / "Glow.link";
    std::ofstream(file, std::ios::binary) << "{}";
    std::filesystem::create_hard_link(file, link);
    LensFlareDefinitionAsset flare(GUID::Null(), file);
    ASSERT_TRUE(flare.Load());
    flare.EditElements().emplace_back();
    ASSERT_EQ(flare.Save(), SaveAnswer::Saved);
    String linked;
    ASSERT_TRUE(ReadFileTextShared(link, linked));
    EXPECT_EQ(std::string(linked), "{}");
    LensFlareDefinitionAsset stored(GUID::Null(), file);
    EXPECT_TRUE(stored.Load());
}

std::string TintRowName(const ::testing::TestParamInfo<TintRow>& info)
{
    return info.param == TintRow::Global ? "GlobalTint" : "ElementTint";
}

INSTANTIATE_TEST_SUITE_P(AssetRows, LensFlareColorPickerTests,
    ::testing::Values(TintRow::Global, TintRow::Element), TintRowName);
} // namespace
} // namespace GameEngine
