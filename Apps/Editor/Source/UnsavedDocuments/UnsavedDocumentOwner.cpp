#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include "Logger/Logger.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/ChangedFileQuestion.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// Never destroyed: a static registry can hold an owner that ends after the other statics of this file.
std::vector<UnsavedDocumentOwner*>& Owners()
{
    static std::vector<UnsavedDocumentOwner*>& s_Owners = *new std::vector<UnsavedDocumentOwner*>();
    return s_Owners;
}

// Saves the owners from `next` on. An owner can wait for an answer, and an owner can come or go meanwhile.
void SaveOwners(std::size_t next, UIElement* questionRoot, std::vector<std::string> notInTheirFiles,
                DocumentsSaved onDone)
{
    while (next < Owners().size() && Owners()[next]->UnsavedDocumentNames().empty())
        ++next;
    if (next >= Owners().size())
    {
        onDone(std::move(notInTheirFiles));
        return;
    }
    Owners()[next]->SaveUnsavedDocuments(
        questionRoot, [next, asks = questionRoot != nullptr, root = UIElement::MakeWeakRef(questionRoot),
                       notInTheirFiles = std::move(notInTheirFiles),
                       onDone = std::move(onDone)](std::vector<std::string> ofThisOwner) mutable
        {
            if (asks && !root.Get())
                return;
            // Now and not at the end, because a Cancel in a later owner ends the save.
            for (const std::string& text : ofThisOwner)
                Logger::Log::Error("Editor: {}", text);
            std::ranges::move(ofThisOwner, std::back_inserter(notInTheirFiles));
            SaveOwners(next + 1, root.Get(), std::move(notInTheirFiles), std::move(onDone));
        });
}
} // namespace

UnsavedDocumentOwner::UnsavedDocumentOwner()
{
    Owners().push_back(this);
}

UnsavedDocumentOwner::~UnsavedDocumentOwner()
{
    std::erase(Owners(), this);
}

std::vector<std::string> NamesOfAllUnsavedDocuments()
{
    std::vector<std::string> names;
    for (const UnsavedDocumentOwner* owner : Owners())
        std::ranges::move(owner->UnsavedDocumentNames(), std::back_inserter(names));
    return names;
}

void SaveAllUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone)
{
    SaveOwners(0, questionRoot, {}, std::move(onDone));
}

void DiscardAllUnsavedDocuments()
{
    // First, so that no answer writes the edits after they are dropped. A save that waits for an answer ends too.
    CancelChangedFileQuestions();
    for (std::size_t i = 0; i < Owners().size(); ++i)
        Owners()[i]->DiscardUnsavedDocuments();
}

void TakeNewTextsOfAllDocuments(const UndoRedoService* history)
{
    if (history && (history->HasOpenInteractiveEdit() || history->HasHeldGesture()))
        return;
    for (std::size_t i = 0; i < Owners().size(); ++i)
        Owners()[i]->TakeNewTexts();
}

} // namespace GameEngine::Editor
