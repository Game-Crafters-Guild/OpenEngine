#include "UnsavedDocuments/ChangedFileQuestion.h"

#include "Assets/AssetPathKey.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Panels/SaveSceneChangesModal.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kQuestionId = "ChangedFileQuestion";

using QuestionRef = UIElement::WeakRef<SaveSceneChangesModal>;

// The question of each window that asked one. Never destroyed: a panel can end after the other statics of this file.
std::vector<QuestionRef>& Questions()
{
    static std::vector<QuestionRef>& s_Questions = *new std::vector<QuestionRef>();
    return s_Questions;
}

SaveSceneChangesModal* FindQuestion(UIElement& windowRoot)
{
    return dynamic_cast<SaveSceneChangesModal*>(windowRoot.FindById(HashStringId(kQuestionId)));
}
} // namespace

UIElement& WindowRootOf(UIElement& element)
{
    UIManager* manager = element.GetOwnerManager();
    UIElement* root = manager ? manager->GetRootElement() : nullptr;
    return root ? *root : element;
}

std::function<void()> AskAboutChangedFile(UIElement& anchor, std::string_view kind, const std::filesystem::path& file,
                                          ChangedFileAnswers answers)
{
    UIElement& root = WindowRootOf(anchor);
    SaveSceneChangesModal* question = FindQuestion(root);
    if (question && question->IsVisible())
    {
        question->ChooseCancel();
    }
    else if (!question)
    {
        question = InspectorUI::AddControl(&root, std::make_unique<SaveSceneChangesModal>("changed-file"));
        question->SetId(kQuestionId);
        std::erase_if(Questions(), [](const QuestionRef& closed) { return !closed.Get(); });
        Questions().push_back(UIElement::MakeWeakRef(question));
    }
    // Empty after the answer.
    const auto waiting = std::make_shared<std::optional<ChangedFileAnswers>>(std::move(answers));
    const auto answer = [waiting](std::function<void()> ChangedFileAnswers::*which)
    {
        const std::optional<ChangedFileAnswers> taken = std::exchange(*waiting, std::nullopt);
        if (taken && (*taken).*which)
            ((*taken).*which)();
    };
    question->SetOnSave([answer] { answer(&ChangedFileAnswers::Reload); });
    question->SetOnDontSave([answer] { answer(&ChangedFileAnswers::Replace); });
    question->SetOnCancel([answer] { answer(&ChangedFileAnswers::Cancel); });
    question->Show(std::format("{} Changed on Disk", kind),
                   std::format("\"{}\" changed on disk.\nReplace the disk version with the one in the editor, reload "
                               "it and lose the edits that are not saved, or cancel.",
                               OnDiskFileName(file)),
                   {.Save = "Reload from Disk", .DontSave = "Replace Disk Version", .SaveLosesData = true});
    return [waiting, questionRef = UIElement::MakeWeakRef(question)]
    {
        if (SaveSceneChangesModal* asked = questionRef.Get(); asked && waiting->has_value())
            asked->ChooseCancel();
    };
}

void CancelChangedFileQuestions()
{
    // By index: what a Cancel does can ask in another window.
    for (std::size_t i = 0; i < Questions().size(); ++i)
        if (SaveSceneChangesModal* question = Questions()[i].Get(); question && question->IsVisible())
            question->ChooseCancel();
}

} // namespace GameEngine::Editor
