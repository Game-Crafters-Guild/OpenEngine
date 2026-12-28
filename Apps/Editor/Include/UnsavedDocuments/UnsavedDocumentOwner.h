#pragma once

#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::Editor
{
class UndoRedoService;

/// Takes the end of a save of unsaved documents: one text for each document that is not in its own file, with its name
/// and why. Empty when each one is saved.
using DocumentsSaved = std::function<void(std::vector<std::string> notInTheirFiles)>;

/// A part of the editor that holds documents with unsaved edits outside the scene: a panel, or what several windows
/// share. It is in the list of owners from its constructor to its destructor. The question before a quit and before
/// another project opens (SceneEditorController::PromptSaveBefore) is for the scene and for each owner in the list.
/// Main thread only.
class UnsavedDocumentOwner
{
  public:
    UnsavedDocumentOwner(const UnsavedDocumentOwner&) = delete;
    UnsavedDocumentOwner& operator=(const UnsavedDocumentOwner&) = delete;

    /// The name of each document with unsaved edits, as the question shows it.
    virtual std::vector<std::string> UnsavedDocumentNames() const = 0;

    /// Saves each of these documents, then runs `onDone`. The owner can ask the user first, in `questionRoot` when no
    /// window shows it. A Cancel ends the save, and `onDone` does not run. With a null `questionRoot` nobody can
    /// answer: the owner asks nothing, writes the work that needs an answer into a new file (FreeRecoveredPath), and
    /// runs `onDone` before it returns.
    virtual void SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone) = 0;

    /// Drops the unsaved edits. Another project opens, and the user chose not to save them.
    virtual void DiscardUnsavedDocuments() = 0;

    /// Once per frame: a document without unsaved edits reads its file again after another program changed it
    /// (DocumentFile::FindsNewText). A document that the user holds waits, when the undo history does not know of the
    /// gesture. An owner that reads its files at another time does nothing here.
    virtual void TakeNewTexts() {}

  protected:
    UnsavedDocumentOwner();
    virtual ~UnsavedDocumentOwner();
};

/// UnsavedDocumentOwner::UnsavedDocumentNames of each owner.
std::vector<std::string> NamesOfAllUnsavedDocuments();

/// UnsavedDocumentOwner::SaveUnsavedDocuments of one owner after the other. `onDone` gets the texts of all of them. It
/// does not run after a Cancel. The Log has each text as soon as its owner gave it.
void SaveAllUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone);

/// UnsavedDocumentOwner::DiscardUnsavedDocuments of each owner, after a cancel of each question about a file that changed on
/// disk (CancelChangedFileQuestions). A save that waits for such an answer does not go on.
void DiscardAllUnsavedDocuments();

/// UnsavedDocumentOwner::TakeNewTexts of each owner. While `history` has an open edit or a held gesture, such as a drag
/// of a node, it does nothing: a document that reads its file ends the open edit. The new texts wait for the end.
void TakeNewTextsOfAllDocuments(const UndoRedoService* history);

} // namespace GameEngine::Editor
