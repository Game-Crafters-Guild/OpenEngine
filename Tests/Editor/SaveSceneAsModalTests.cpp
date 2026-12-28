// The Save As dialog of a scene alone: what it hands to its owner, and when.

#include "Assets/AssetRename.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/SaveSceneAsModal.h"
#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class SaveSceneAsModalTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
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
        m_Modal.SetOnSave([this](const std::filesystem::path& scene) { m_Saved.push_back(scene); });
        m_Name = dynamic_cast<TextField*>(m_Modal.FindById("save-scene-as-name"_sid));
        ASSERT_NE(m_Name, nullptr);
        m_Editor = EditorTesting::FindFirst<TextInput>(*m_Name);
        m_Warning = dynamic_cast<Label*>(m_Modal.FindById("save-scene-as-warning"_sid));
        m_Save = dynamic_cast<Button*>(m_Modal.FindById("save-scene-as-save"_sid));
        ASSERT_TRUE(m_Editor && m_Warning && m_Save);
        m_Modal.Show(m_Folder.Path());
    }

    void SendFocus(EventId event)
    {
        UIEvent focus{};
        focus.Id = event;
        focus.Target = m_Name;
        focus.CurrentTarget = m_Name;
        m_Name->DispatchEvent(focus);
    }

    // The person puts the caret into the name and types one letter in place of the name.
    void TypeALetter()
    {
        SendFocus(kEventFocusIn);
        m_Editor->SelectAll();
        m_Editor->OnChar(static_cast<unsigned int>('a'));
        ASSERT_EQ(m_Name->GetValue(), "a");
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_save_as_modal")};
    SaveSceneAsModal m_Modal;
    TextField* m_Name = nullptr;
    TextInput* m_Editor = nullptr;
    Label* m_Warning = nullptr;
    Button* m_Save = nullptr;
    std::vector<std::filesystem::path> m_Saved;
};

// The dialog in a window, open for `folder` with the caret in the name. Its owner writes "the new scene".
struct OpenDialog
{
    OpenDialog(Rendering::IDevice* device, const std::filesystem::path& folder) : Ui(device)
    {
        Ui.SetLayoutSizeOverride(800, 600);
        auto modal = std::make_unique<SaveSceneAsModal>();
        Modal = modal.get();
        Modal->SetOnSave([](const std::filesystem::path& scene)
                         { std::ofstream(scene, std::ios::binary) << "the new scene"; });
        Name = dynamic_cast<TextField*>(Modal->FindById("save-scene-as-name"_sid));
        Save = dynamic_cast<Button*>(Modal->FindById("save-scene-as-save"_sid));
        // So high that it is still under the mouse when the line of the question has moved it down.
        Save->Style().Set(Style::Width, StyleLength::Px(80.0f)).Set(Style::Height, StyleLength::Px(80.0f));
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::move(modal));
        Ui.SetRoot(std::move(root));
        Modal->Show(folder);
        Ui.DrainDeferredActionsOnce();
        Frames();
    }

    void Frames()
    {
        for (int frame = 0; frame < 3; ++frame)
            Ui.Update(1.0f / 60.0f, /*interactive=*/true);
    }

    // Moves the mouse to `side` of the width of the button.
    void PointAtSave(float side)
    {
        MouseX = Save->GetLayoutX() + Save->GetLayoutWidth() * side;
        MouseY = Save->GetLayoutY() + Save->GetLayoutHeight() * 0.5f;
        Ui.OnMouseMove(MouseX, MouseY);
        Frames();
    }

    bool IsMouseOnSave() const
    {
        const float x = MouseX - Save->GetLayoutX();
        const float y = MouseY - Save->GetLayoutY();
        return x >= 0.0f && x < Save->GetLayoutWidth() && y >= 0.0f && y < Save->GetLayoutHeight();
    }

    // Two clicks without a move between them are a double click.
    void Click()
    {
        Ui.OnMouseButton(0, true);
        Frames();
        Ui.OnMouseButton(0, false);
        Frames();
    }

    void HoldEnter()
    {
        Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
        for (int repeat = 0; repeat < 3; ++repeat)
            Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionRepeat, 0);
        Ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionRelease, 0);
    }

    UIManager Ui;
    SaveSceneAsModal* Modal = nullptr;
    TextField* Name = nullptr;
    Button* Save = nullptr;
    float MouseX = 0.0f;
    float MouseY = 0.0f;
};

// The person types the name of a file that is there and clicks Save once. The click also takes the focus out of the
// name, so the dialog hears of the click and of the end of the typing. It asks. The second press of a double click comes
// before the person has read the question, and only a later click is the answer.
TEST_F(SaveSceneAsModalTests, AClickOnSaveAsksBeforeItReplacesAFile)
{
    SharedDeviceReleaseRetirement releaseRetirement; // destroyed last, after the manager released its buffers
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::filesystem::path file = m_Folder.Path() / "a.scene";
    std::ofstream(file, std::ios::binary) << "the old scene";
    OpenDialog dialog(device, m_Folder.Path());
    ASSERT_EQ(dialog.Ui.GetFocusedElementId(), dialog.Name->GetId()) << "the dialog opens with the caret in the name";
    dialog.Ui.OnChar('a');
    ASSERT_EQ(dialog.Name->GetValue(), "a");

    dialog.PointAtSave(0.25f);
    dialog.Click();
    EXPECT_EQ(ReadText(file), "the old scene") << "one click asked and answered";
    EXPECT_EQ(dialog.Save->GetText(), "Overwrite");
    ASSERT_TRUE(dialog.IsMouseOnSave()) << "the premise: the second press hits the button";
    dialog.Click();
    EXPECT_EQ(ReadText(file), "the old scene") << "a double click asked and answered";
    EXPECT_TRUE(dialog.Modal->IsVisible());
    EXPECT_EQ(dialog.Save->GetText(), "Overwrite");

    dialog.PointAtSave(0.75f);
    dialog.Click();
    EXPECT_EQ(ReadText(file), "the new scene");
    EXPECT_FALSE(dialog.Modal->IsVisible());
}

// A key that the person holds comes again and again. Enter asks about the file, in the name and on the Save button, and
// never answers. Another name is a new request.
TEST_F(SaveSceneAsModalTests, AHeldEnterAsksAndNeverAnswers)
{
    const std::filesystem::path file = m_Folder.Path() / "a.scene";
    std::ofstream(file, std::ios::binary) << "the old scene";
    for (const bool isOnTheButton : {false, true})
    {
        SCOPED_TRACE(isOnTheButton ? "on the Save button" : "in the name");
        OpenDialog dialog(nullptr, m_Folder.Path());
        dialog.Ui.OnChar('a');
        ASSERT_EQ(dialog.Name->GetValue(), "a");
        if (isOnTheButton)
            dialog.Ui.FocusElement(dialog.Save);
        dialog.HoldEnter();
        EXPECT_EQ(ReadText(file), "the old scene");
        EXPECT_TRUE(dialog.Modal->IsVisible());
        EXPECT_EQ(dialog.Save->GetText(), "Overwrite");

        dialog.Ui.OnChar(isOnTheButton ? 'c' : 'b');
        dialog.HoldEnter();
        EXPECT_EQ(ReadText(m_Folder.Path() / (dialog.Name->GetValue() + ".scene")), "the new scene");
        EXPECT_NE(dialog.Name->GetValue(), "a") << "the question left the caret somewhere else";
        EXPECT_FALSE(dialog.Modal->IsVisible());
        EXPECT_EQ(dialog.Save->GetText(), "Save") << "the closed dialog asked about the file that it had made";
    }
    EXPECT_EQ(ReadText(file), "the old scene");
}

// Both Enter keys save from the name. With the focus on Cancel neither of them does.
TEST_F(SaveSceneAsModalTests, EnterOnCancelSavesNothing)
{
    const std::filesystem::path file = m_Folder.Path() / "a.scene";
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter})
    {
        SCOPED_TRACE(key == Input::kKeyCode_Enter ? "Enter" : "Enter of the number pad");
        OpenDialog dialog(nullptr, m_Folder.Path());
        dialog.Ui.OnChar('a');
        ASSERT_EQ(dialog.Name->GetValue(), "a");
        dialog.Ui.FocusElement(dialog.Modal->FindById("save-scene-as-cancel"_sid));
        dialog.Ui.OnKey(key, Input::kKeyActionPress, 0);
        EXPECT_FALSE(std::filesystem::exists(file));

        dialog.Modal->Show(m_Folder.Path());
        dialog.Ui.DrainDeferredActionsOnce();
        dialog.Ui.OnChar('b');
        dialog.Ui.OnKey(key, Input::kKeyActionPress, 0);
        EXPECT_EQ(ReadText(m_Folder.Path() / (dialog.Name->GetValue() + ".scene")), "the new scene");
        EXPECT_FALSE(dialog.Modal->IsVisible());
        EXPECT_FALSE(std::filesystem::exists(file)) << "the second name is the first one";
        std::filesystem::remove(m_Folder.Path() / (dialog.Name->GetValue() + ".scene"));
    }
}

// A click on Browse or Cancel takes the focus out of the name, and Escape ends the edit of it. Neither is an answer.
TEST_F(SaveSceneAsModalTests, OnlyEnterInTheNameSavesTheScene)
{
    ASSERT_NO_FATAL_FAILURE(TypeALetter());
    SendFocus(kEventFocusOut);
    EXPECT_TRUE(m_Saved.empty()) << "the focus left the name";

    m_Modal.Show(m_Folder.Path());
    ASSERT_NO_FATAL_FAILURE(TypeALetter());
    m_Name->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    EXPECT_TRUE(m_Saved.empty()) << "Escape gave the name back";
    EXPECT_TRUE(m_Modal.IsVisible());

    m_Modal.Show(m_Folder.Path());
    ASSERT_NO_FATAL_FAILURE(TypeALetter());
    m_Saved.clear();
    m_Name->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(m_Saved, std::vector{(m_Folder.Path() / "a.scene").lexically_normal()});
    EXPECT_FALSE(m_Modal.IsVisible());
}

struct TypedSceneName
{
    std::string Typed;
    std::string File;
};

// The names have letters with accents, letters of three other scripts, a dot in the name, the extension of the file,
// and spaces around the name.
TEST_F(SaveSceneAsModalTests, ASceneKeepsEveryLetterOfTheNameThatThePersonTypes)
{
    const TypedSceneName names[] = {
        {"Caf\xC3\xA9 \xC3\x9C" "ber", "Caf\xC3\xA9 \xC3\x9C" "ber.scene"},
        {"\xCE\xA9\xD7\x90 \xE5\x90\x8D", "\xCE\xA9\xD7\x90 \xE5\x90\x8D.scene"},
        {"Level 1-2_b (old) v1.2", "Level 1-2_b (old) v1.2.scene"},
        {"Level.SCENE", "Level.scene"},
        {" Level ", "Level.scene"},
    };
    for (const TypedSceneName& name : names)
    {
        SCOPED_TRACE(name.Typed);
        m_Saved.clear();
        m_Modal.Show(m_Folder.Path());
        m_Name->SetValue(name.Typed);
        m_Save->TriggerClick();
        EXPECT_EQ(m_Saved, std::vector{(m_Folder.Path() / PathFromUtf8(name.File)).lexically_normal()});
        EXPECT_FALSE(m_Modal.IsVisible());
    }
}

// The dialog says what is wrong with a name in the words of a rename in the Assets panel, and saves nothing under
// another name. The next letter takes the text away.
TEST_F(SaveSceneAsModalTests, ANameThatNoSystemTakesIsRefusedWithTheReason)
{
    for (const std::string name : {"", "a/b", "a:b", "what?", "Level.", ".hidden", "CON", "nul.old"})
    {
        SCOPED_TRACE(name);
        m_Name->SetValue(name);
        m_Save->TriggerClick();
        EXPECT_TRUE(m_Saved.empty());
        EXPECT_TRUE(m_Modal.IsVisible());
        EXPECT_TRUE(m_Warning->HasClass("visible"));
        EXPECT_EQ(m_Warning->GetText(), Editor::DescribeAssetNameProblem(name, ".scene"));
    }

    ASSERT_NO_FATAL_FAILURE(TypeALetter());
    EXPECT_FALSE(m_Warning->HasClass("visible"));
    m_Save->TriggerClick();
    EXPECT_EQ(m_Saved.size(), 1u);
}

} // namespace
} // namespace GameEngine
