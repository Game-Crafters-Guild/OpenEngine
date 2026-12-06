#include "Panels/SaveSceneChangesModal.h"
#include "Panels/Script/ScriptEditorPanel.h"
#include "Panels/Script/ScriptHistoryDocument.h"
#include "Panels/Script/ScriptTextArea.h"
#include "Panels/Script/ScriptTextEditCommand.h"
#include "RobotoTestFont.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestTempDir.h"
#include "UndoRedo/UndoRedoService.h"

#include "FileSystem/SharedFileRead.h"
#include "Types/StringId.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIManager.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Editor
{
namespace
{
class ScriptDocumentDiskTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ScriptDocumentDiskTests");
        std::filesystem::create_directories(m_Root);
        m_Preferences = std::make_unique<ScopedEditorUserDataRoot>(m_Root / "preferences");
        m_Path = m_Root / "script.txt";
        WriteDisk("original");
        OpenPanel();
        m_Document = ScriptHistoryDocument::Open(m_Path, "original");
    }

    void TearDown() override
    {
        m_UiManager.reset();
        m_AttachedPanel = nullptr;
        m_Panel.reset();
        m_Preferences.reset();
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    ScriptEditorPanel* Panel() const
    {
        return m_Panel ? m_Panel.get() : m_AttachedPanel;
    }

    void AttachPanelToUiManagerWithFont()
    {
        const std::vector<uint8_t> fontBytes = UITesting::LoadStagedFontBytes("Roboto-Regular.ttf");
        ASSERT_FALSE(fontBytes.empty()) << "Roboto-Regular.ttf must be staged beside the test executable";
        m_UiManager = std::make_unique<UIManager>(nullptr);
        ASSERT_TRUE(m_UiManager->SetDefaultFontBytes(fontBytes));
        auto root = std::make_unique<UIElement>();
        m_AttachedPanel = m_Panel.get();
        root->AddChild(std::move(m_Panel));
        m_UiManager->SetRoot(std::move(root));
        ASSERT_EQ(m_TextArea->GetOwnerManager(), m_UiManager.get());
    }

    static std::string BuildNumberedLines(int lineCount, int emptyLineIndex = -1)
    {
        std::string text;
        for (int line = 0; line < lineCount; ++line)
        {
            if (line > 0)
                text += '\n';
            if (line == emptyLineIndex)
                continue;
            const int tens = line / 10;
            const int ones = line % 10;
            text += "line";
            text += static_cast<char>('0' + tens);
            text += static_cast<char>('0' + ones);
        }
        return text;
    }

    void OpenPanel()
    {
        m_Panel = std::make_unique<ScriptEditorPanel>();
        m_Panel->SetUndoRedoService(&m_History);
        ASSERT_TRUE(m_Panel->OpenScript(m_Path));
        m_TextArea = dynamic_cast<ScriptTextArea*>(m_Panel->FindById(HashStringId("ScriptEditorTextArea")));
        ASSERT_NE(m_TextArea, nullptr);
    }

    void WriteDisk(const std::string& text)
    {
        std::ofstream file(m_Path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(file.is_open());
        file << text;
        ASSERT_TRUE(file.good());
    }

    std::string ReadDisk() const
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(m_Path, text));
        return text;
    }

    void EditLocal()
    {
        const std::string before = m_Document->GetText();
        m_Document->SetText("local");
        m_History.CommitAlreadyApplied(std::make_unique<ScriptTextEditCommand>(m_Document, before, "local"));
        m_Document->Changed().Invoke();
    }

    SaveSceneChangesModal* ConflictModal() const
    {
        return dynamic_cast<SaveSceneChangesModal*>(m_Panel->FindById(HashStringId("ScriptDiskConflictModal")));
    }

    ScrollView* PanelScrollView() const
    {
        for (UIElement* element = m_TextArea ? m_TextArea->GetParent() : nullptr; element; element = element->GetParent())
        {
            if (auto* scroll = dynamic_cast<ScrollView*>(element))
                return scroll;
        }
        return nullptr;
    }

    std::shared_ptr<ScriptHistoryDocument> OpenCustomScript(const std::string& filename, const std::string& text)
    {
        const std::filesystem::path path = m_Root / filename;
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        EXPECT_TRUE(file.is_open());
        file << text;
        EXPECT_TRUE(file.good());
        file.close();
        EXPECT_TRUE(Panel()->OpenScript(path));
        return ScriptHistoryDocument::Open(path, text);
    }

    void CommitScriptEdit(const std::shared_ptr<ScriptHistoryDocument>& document, const std::string& nextText)
    {
        const std::string before = document->GetText();
        document->SetText(nextText);
        m_History.CommitAlreadyApplied(std::make_unique<ScriptTextEditCommand>(document, before, nextText));
        m_History.CommitPendingEdit();
        document->Changed().Invoke();
    }

    std::filesystem::path m_Root;
    std::filesystem::path m_Path;
    std::unique_ptr<ScopedEditorUserDataRoot> m_Preferences;
    UndoRedoService m_History;
    std::shared_ptr<ScriptHistoryDocument> m_Document;
    std::unique_ptr<UIManager> m_UiManager;
    ScriptEditorPanel* m_AttachedPanel = nullptr;
    std::unique_ptr<ScriptEditorPanel> m_Panel;
    ScriptTextArea* m_TextArea = nullptr;
};

TEST_F(ScriptDocumentDiskTest, ReopeningASavedScriptLoadsExternalTextAndSavePreservesIt)
{
    EditLocal();
    ASSERT_TRUE(m_Panel->SaveScript());
    m_Panel.reset();
    WriteDisk("external");
    OpenPanel();
    EXPECT_EQ(m_TextArea->GetValue(), "external");
    EXPECT_FALSE(m_Document->IsDirty());
    ASSERT_TRUE(m_Panel->SaveScript());
    EXPECT_EQ(ReadDisk(), "external");
}

TEST_F(ScriptDocumentDiskTest, CancellingAConflictingSavePreservesBothVersions)
{
    EditLocal();
    WriteDisk("external");
    EXPECT_FALSE(m_Panel->SaveScript());
    EXPECT_EQ(ReadDisk(), "external");
    EXPECT_EQ(m_TextArea->GetValue(), "local");
    ASSERT_NE(ConflictModal(), nullptr);
    ASSERT_TRUE(ConflictModal()->IsVisible());
    EXPECT_NE(m_Panel->GetTitle().find("disk changed"), std::string::npos);
    ConflictModal()->ChooseCancel();
    EXPECT_EQ(ReadDisk(), "external");
    EXPECT_TRUE(m_Document->IsDirty());
    EXPECT_TRUE(m_Document->HasDiskConflict());
}

TEST_F(ScriptDocumentDiskTest, ReopeningADirtyScriptAllowsReloadingTheDiskVersion)
{
    EditLocal();
    m_Panel.reset();
    WriteDisk("external");
    OpenPanel();
    EXPECT_EQ(m_TextArea->GetValue(), "local");
    EXPECT_TRUE(m_Document->HasDiskConflict());
    ASSERT_FALSE(m_Panel->SaveScript());
    ASSERT_NE(ConflictModal(), nullptr);
    ConflictModal()->ChooseDontSave();
    EXPECT_EQ(m_TextArea->GetValue(), "external");
    EXPECT_EQ(ReadDisk(), "external");
    EXPECT_FALSE(m_Document->IsDirty());
    EXPECT_FALSE(m_Document->HasDiskConflict());
}

TEST_F(ScriptDocumentDiskTest, ConfirmedOverwriteSavesLocalText)
{
    EditLocal();
    WriteDisk("external");
    ASSERT_FALSE(m_Panel->SaveScript());
    ASSERT_NE(ConflictModal(), nullptr);
    ConflictModal()->ChooseSave();
    EXPECT_EQ(ReadDisk(), "local");
    EXPECT_FALSE(m_Document->IsDirty());
    EXPECT_FALSE(m_Document->HasDiskConflict());
    EXPECT_FALSE(ConflictModal()->IsVisible());
}

TEST_F(ScriptDocumentDiskTest, AnotherDiskChangeWhileThePromptIsOpenRequiresNewConfirmation)
{
    EditLocal();
    WriteDisk("external");
    ASSERT_FALSE(m_Panel->SaveScript());
    ASSERT_NE(ConflictModal(), nullptr);
    WriteDisk("newer external");
    ConflictModal()->ChooseSave();
    EXPECT_EQ(ReadDisk(), "newer external");
    ASSERT_TRUE(ConflictModal()->IsVisible());
    ConflictModal()->ChooseSave();
    EXPECT_EQ(ReadDisk(), "local");
}

TEST_F(ScriptDocumentDiskTest, AConflictPromptCannotSaveADifferentOpenScript)
{
    EditLocal();
    WriteDisk("external");
    ASSERT_FALSE(m_Panel->SaveScript());
    ASSERT_NE(ConflictModal(), nullptr);
    const auto otherPath = m_Root / "other.txt";
    {
        std::ofstream file(otherPath);
        file << "other";
    }
    ASSERT_TRUE(m_Panel->OpenScript(otherPath));
    ConflictModal()->ChooseSave();
    EXPECT_EQ(ReadDisk(), "external");
    EXPECT_EQ(m_TextArea->GetValue(), "other");
}

TEST_F(ScriptDocumentDiskTest, QuitWaitsForAConflictingSaveToBeConfirmed)
{
    EditLocal();
    WriteDisk("external");
    bool proceeded = false;
    m_Panel->PromptSaveBeforeQuit([&proceeded] { proceeded = true; });
    SaveSceneChangesModal* quitModal = nullptr;
    for (const auto& child : m_Panel->GetChildren())
        if (auto* modal = dynamic_cast<SaveSceneChangesModal*>(child.get()))
            quitModal = modal;
    ASSERT_NE(quitModal, nullptr);
    quitModal->ChooseSave();
    EXPECT_FALSE(proceeded);
    EXPECT_EQ(ReadDisk(), "external");
    ASSERT_NE(ConflictModal(), nullptr);
    ConflictModal()->ChooseSave();
    EXPECT_TRUE(proceeded);
    EXPECT_EQ(ReadDisk(), "local");
}

TEST_F(ScriptDocumentDiskTest, ClosingThePanelDetachesItsWindowLevelConflictPrompt)
{
    EditLocal();
    WriteDisk("external");
    UIManager manager{nullptr};
    auto root = std::make_unique<UIElement>();
    UIElement* rootElement = root.get();
    ScriptEditorPanel* panel = m_Panel.get();
    root->AddChild(std::move(m_Panel));
    manager.SetRoot(std::move(root));
    ASSERT_EQ(panel->GetOwnerManager(), &manager);
    ASSERT_FALSE(panel->SaveScript());
    auto* modal = dynamic_cast<SaveSceneChangesModal*>(rootElement->FindById(HashStringId("ScriptDiskConflictModal")));
    ASSERT_NE(modal, nullptr);
    const auto weakModal = UIElement::MakeWeakRef(modal);
    rootElement->RemoveChild(panel);
    EXPECT_FALSE(modal->IsVisible());
    modal->ChooseSave();
    EXPECT_EQ(ReadDisk(), "external");
    manager.DrainDeferredActionsOnce();
    EXPECT_EQ(weakModal.Get(), nullptr);
}

TEST_F(ScriptDocumentDiskTest, OpeningAScriptPlacesCaretAtStartAndResetsScroll)
{
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 0);
    EXPECT_EQ(m_TextArea->GetSelectionStart(), m_TextArea->GetSelectionEnd());

    ScrollView* scrollView = PanelScrollView();
    ASSERT_NE(scrollView, nullptr);
    ASSERT_NE(scrollView->GetClipViewport(), nullptr);
    UILayoutAccess::SetLastLayoutRect(*scrollView->GetClipViewport(), 0.0f, 0.0f, 400.0f, 84.0f);
    scrollView->SetContentSize(400.0f, 1200.0f);
    scrollView->SetScrollY(300.0f);
    ASSERT_NEAR(scrollView->GetScrollY(), 300.0f, 0.5f);

    m_TextArea->SetSelection(8, 8);
    ASSERT_EQ(m_TextArea->GetCaretIndex(), 8);

    const std::string openedText = "first line\nsecond line\nthird line";
    ASSERT_NE(OpenCustomScript("opened.txt", openedText), nullptr);

    EXPECT_EQ(m_TextArea->GetValue(), openedText);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 0);
    EXPECT_EQ(m_TextArea->GetSelectionStart(), m_TextArea->GetSelectionEnd());
    EXPECT_FLOAT_EQ(scrollView->GetScrollY(), 0.0f);

    ASSERT_TRUE(m_TextArea->OnChar(static_cast<unsigned int>('X')));
    EXPECT_EQ(m_TextArea->GetValue(), "X" + openedText);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 1);
}

TEST_F(ScriptDocumentDiskTest, ReopeningCurrentScriptKeepsCaretAndScroll)
{
    const std::string content = BuildNumberedLines(40);
    ASSERT_GT(content.size(), 205u);
    const std::filesystem::path scriptPath = m_Root / "reopen_same.txt";
    ASSERT_NE(OpenCustomScript("reopen_same.txt", content), nullptr);

    ScrollView* scrollView = PanelScrollView();
    ASSERT_NE(scrollView, nullptr);
    ASSERT_NE(scrollView->GetClipViewport(), nullptr);
    UILayoutAccess::SetLastLayoutRect(*scrollView->GetClipViewport(), 0.0f, 0.0f, 400.0f, 84.0f);
    scrollView->SetContentSize(400.0f, 1200.0f);
    scrollView->SetScrollY(300.0f);
    ASSERT_NEAR(scrollView->GetScrollY(), 300.0f, 0.5f);

    m_TextArea->SetSelection(205, 205);
    ASSERT_EQ(m_TextArea->GetCaretIndex(), 205);

    ASSERT_TRUE(Panel()->OpenScript(scriptPath));
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 205);
    EXPECT_EQ(m_TextArea->GetSelectionStart(), 205);
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), 205);
    EXPECT_NEAR(scrollView->GetScrollY(), 300.0f, 0.5f);

    // Reopening via an equivalent non-normalized path also keeps caret and scroll.
    const std::filesystem::path equivalentPath = scriptPath.parent_path() / "." / scriptPath.filename();
    ASSERT_TRUE(Panel()->OpenScript(equivalentPath));
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 205);
    EXPECT_NEAR(scrollView->GetScrollY(), 300.0f, 0.5f);
}

TEST_F(ScriptDocumentDiskTest, UndoAndRedoPlaceCaretAtEndOfChangedRangeAndScrollIntoView)
{
    AttachPanelToUiManagerWithFont();
    const std::string base = BuildNumberedLines(40);

    auto document = OpenCustomScript("undo_redo.txt", base);
    ASSERT_NE(document, nullptr);

    ScrollView* scrollView = PanelScrollView();
    ASSERT_NE(scrollView, nullptr);
    ASSERT_NE(scrollView->GetClipViewport(), nullptr);
    constexpr float kViewportHeight = 84.0f;
    UILayoutAccess::SetLastLayoutRect(*scrollView->GetClipViewport(), 0.0f, 0.0f, 400.0f, kViewportHeight);
    scrollView->SetContentSize(400.0f, 1200.0f);

    float probeX = 0.0f;
    float probeY = 0.0f;
    float probeHeight = 0.0f;
    ASSERT_TRUE(m_TextArea->GetBytePositionLocalRect(0u, probeX, probeY, probeHeight));
    ASSERT_GT(probeHeight, 0.0f);

    // Edit line 1 ("line01" at bytes 7..13) by inserting "_ADDED".
    const size_t line1End = base.find('\n', 7);
    ASSERT_EQ(line1End, 13u);
    const std::string editedLine1 = base.substr(0, line1End) + "_ADDED" + base.substr(line1End);
    CommitScriptEdit(document, editedLine1);
    ASSERT_EQ(m_TextArea->GetValue(), editedLine1);

    const float lineAdvance = m_TextArea->GetLineAdvancePx();
    const ResolvedStyle& areaStyle = m_TextArea->GetResolvedStyle();
    const float topInset = areaStyle.Layout.Padding.Top + areaStyle.Layout.BorderWidth.Top;
    const float line1Top = topInset + 1.0f * lineAdvance;
    const float line1Bottom = line1Top + lineAdvance;

    // Scroll far below line 1 and place the caret elsewhere before undoing.
    scrollView->SetScrollY(400.0f);
    ASSERT_NEAR(scrollView->GetScrollY(), 400.0f, 0.5f);
    m_TextArea->SetSelection(200, 200);

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(m_TextArea->GetValue(), base);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(line1End));
    EXPECT_EQ(m_TextArea->GetSelectionStart(), static_cast<int>(line1End));
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), static_cast<int>(line1End));
    EXPECT_LE(scrollView->GetScrollY(), line1Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line1Bottom - 0.5f);

    // Scroll far below line 1 and move caret to start before redoing.
    scrollView->SetScrollY(400.0f);
    ASSERT_NEAR(scrollView->GetScrollY(), 400.0f, 0.5f);
    m_TextArea->SetSelection(0, 0);

    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_EQ(m_TextArea->GetValue(), editedLine1);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(line1End + 6));
    EXPECT_EQ(m_TextArea->GetSelectionStart(), static_cast<int>(line1End + 6));
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), static_cast<int>(line1End + 6));
    EXPECT_LE(scrollView->GetScrollY(), line1Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line1Bottom - 0.5f);

    // Edit line 35 near the bottom, scroll back to the top, and verify undo scrolls down to line 35.
    const size_t line35Start = editedLine1.find("line35");
    ASSERT_NE(line35Start, std::string::npos);
    const size_t line35End = line35Start + 6;
    const std::string editedLine35 = editedLine1.substr(0, line35End) + "_TAIL" + editedLine1.substr(line35End);
    CommitScriptEdit(document, editedLine35);
    ASSERT_EQ(m_TextArea->GetValue(), editedLine35);

    scrollView->SetScrollY(0.0f);
    ASSERT_FLOAT_EQ(scrollView->GetScrollY(), 0.0f);
    m_TextArea->SetSelection(0, 0);

    const float line35Top = topInset + 35.0f * lineAdvance;
    const float line35Bottom = line35Top + lineAdvance;

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(m_TextArea->GetValue(), editedLine1);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(line35End));
    EXPECT_EQ(m_TextArea->GetSelectionStart(), static_cast<int>(line35End));
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), static_cast<int>(line35End));
    EXPECT_LE(scrollView->GetScrollY(), line35Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line35Bottom - 0.5f);
}

TEST_F(ScriptDocumentDiskTest, UndoAndRedoKeepCaretOnUtf8LeadByte)
{
    // Both "\xC3\xA9" ('e' with acute) and "\xC2\xA9" (copyright) end with continuation byte 0xA9,
    // so a raw byte suffix diff lands on byte 7 inside the two-byte character unless snapped back.
    const std::string original = "alpha \xC3\xA9 omega";
    const std::string edited = "alpha \xC2\xA9 omega";
    ASSERT_EQ(original.size(), 14u);
    ASSERT_EQ(edited.size(), 14u);

    auto document = OpenCustomScript("utf8_undo.txt", original);
    ASSERT_NE(document, nullptr);

    CommitScriptEdit(document, edited);
    ASSERT_EQ(m_TextArea->GetValue(), edited);

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(m_TextArea->GetValue(), original);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 6);
    EXPECT_EQ(m_TextArea->GetSelectionStart(), 6);
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), 6);
    EXPECT_NE(static_cast<unsigned char>(m_TextArea->GetValue()[6]) & 0xC0u, 0x80u);

    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_EQ(m_TextArea->GetValue(), edited);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 6);
    EXPECT_EQ(m_TextArea->GetSelectionStart(), 6);
    EXPECT_EQ(m_TextArea->GetSelectionEnd(), 6);

    ASSERT_TRUE(m_TextArea->OnChar(static_cast<unsigned int>('X')));
    EXPECT_EQ(m_TextArea->GetValue(), "alpha X\xC2\xA9 omega");
    EXPECT_EQ(m_TextArea->GetCaretIndex(), 7);
}

TEST_F(ScriptDocumentDiskTest, UndoAndRedoToEmptyLineScrollIntoView)
{
    AttachPanelToUiManagerWithFont();
    constexpr int kEmptyLineIndex = 20;
    const std::string base = BuildNumberedLines(40, kEmptyLineIndex);
    const size_t emptyLineByte = base.find("\n\n");
    ASSERT_NE(emptyLineByte, std::string::npos);
    const size_t emptyLineStart = emptyLineByte + 1u;
    ASSERT_EQ(base[emptyLineStart], '\n');

    auto document = OpenCustomScript("undo_empty_line.txt", base);
    ASSERT_NE(document, nullptr);

    ScrollView* scrollView = PanelScrollView();
    ASSERT_NE(scrollView, nullptr);
    ASSERT_NE(scrollView->GetClipViewport(), nullptr);
    constexpr float kViewportHeight = 84.0f;
    UILayoutAccess::SetLastLayoutRect(*scrollView->GetClipViewport(), 0.0f, 0.0f, 400.0f, kViewportHeight);
    scrollView->SetContentSize(400.0f, 1200.0f);

    const float lineAdvance = m_TextArea->GetLineAdvancePx();
    const ResolvedStyle& areaStyle = m_TextArea->GetResolvedStyle();
    const float topInset = areaStyle.Layout.Padding.Top + areaStyle.Layout.BorderWidth.Top;
    const float expectedLine20Top = topInset + static_cast<float>(kEmptyLineIndex) * lineAdvance;

    float line20X = 0.0f;
    float line20Top = 0.0f;
    float line20Height = 0.0f;
    ASSERT_TRUE(m_TextArea->GetBytePositionLocalRect(emptyLineStart, line20X, line20Top, line20Height));
    ASSERT_NEAR(line20Top, expectedLine20Top, 0.5f);
    ASSERT_NEAR(line20Height, lineAdvance, 0.5f);
    const float line20Bottom = line20Top + line20Height;

    const std::string edited = base.substr(0, emptyLineStart) + "filled" + base.substr(emptyLineStart);
    CommitScriptEdit(document, edited);
    ASSERT_EQ(m_TextArea->GetValue(), edited);

    // Scroll far below empty line 20 and undo back to the empty line: must scroll UP to line 20, not the end of file.
    scrollView->SetScrollY(700.0f);
    ASSERT_NEAR(scrollView->GetScrollY(), 700.0f, 0.5f);
    m_TextArea->SetSelection(0, 0);

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(m_TextArea->GetValue(), base);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(emptyLineStart));
    EXPECT_LE(scrollView->GetScrollY(), line20Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line20Bottom - 0.5f);

    // Scroll to the top, redo to restore "filled", then scroll back to the top and undo again (scrolling DOWN to empty line 20).
    scrollView->SetScrollY(0.0f);
    ASSERT_FLOAT_EQ(scrollView->GetScrollY(), 0.0f);
    ASSERT_TRUE(m_History.CanRedo());
    m_History.Redo();
    EXPECT_EQ(m_TextArea->GetValue(), edited);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(emptyLineStart + 6u));
    EXPECT_LE(scrollView->GetScrollY(), line20Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line20Bottom - 0.5f);

    scrollView->SetScrollY(0.0f);
    ASSERT_FLOAT_EQ(scrollView->GetScrollY(), 0.0f);
    m_TextArea->SetSelection(0, 0);

    ASSERT_TRUE(m_History.CanUndo());
    m_History.Undo();
    EXPECT_EQ(m_TextArea->GetValue(), base);
    EXPECT_EQ(m_TextArea->GetCaretIndex(), static_cast<int>(emptyLineStart));
    EXPECT_LE(scrollView->GetScrollY(), line20Top + 0.5f);
    EXPECT_GE(scrollView->GetScrollY() + kViewportHeight, line20Bottom - 0.5f);
}
} // namespace
} // namespace GameEngine::Editor
