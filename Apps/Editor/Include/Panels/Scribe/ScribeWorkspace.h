#pragma once

#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::AIECS
{
class AiRegistry;
}

namespace GameEngine::Editor
{
class ScribeDocument;
class UndoRedoService;

/// Saves `document`. When its file changed on disk, the user answers in the window of `anchor` first
/// (AskAboutChangedFile). `onSaved` runs after the save or after Reload from Disk, with the reason when the program is
/// not saved, else with an empty text. `onCancel` runs after Cancel.
void SaveProgramOrAsk(const std::shared_ptr<ScribeDocument>& document, UIElement& anchor,
                      std::function<void(const std::string& error)> onSaved, std::function<void()> onCancel);

/// The program file that the Scribe panel shows. The asset opener opens a file here and the panel reads it,
/// so a file opens whether the panel exists yet or not. Main thread only.
class ScribeWorkspace : public UnsavedDocumentOwner
{
  public:
    ScribeWorkspace(UndoRedoService* undo, const AIECS::AiRegistry* names);

    /// Shows `path`. When the shown program has unsaved edits, the file waits for ConfirmPendingOpen or
    /// CancelPendingOpen. A file that does not read keeps the shown program and sets the open error.
    void Open(const std::filesystem::path& path);
    /// The file that waits to open; empty when no file waits.
    const std::filesystem::path& GetPendingOpen() const { return m_PendingOpen; }
    /// Opens the file that waits. The unsaved edits of the shown program are lost.
    void ConfirmPendingOpen();
    void CancelPendingOpen() { m_PendingOpen.clear(); }

    /// Null before the first open that read its file.
    const std::shared_ptr<ScribeDocument>& GetDocument() const { return m_Document; }
    /// Why the last open failed, with the fix; empty after an open that read the file.
    const std::string& GetOpenError() const { return m_OpenError; }
    /// The registry whose names the program is checked against; the fields offer its names.
    const AIECS::AiRegistry* GetNames() const { return m_Names; }

    // The shown program. The save also writes a program with refusals, which the panel shows at the next open. The
    // discard closes the program.
    std::vector<std::string> UnsavedDocumentNames() const override;
    void SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone) override;
    void DiscardUnsavedDocuments() override;
    void TakeNewTexts() override;

  private:
    void Load(const std::filesystem::path& path);
    // Writes the program into a new file beside its own, which another program changed, and shows the file's program. Says
    // where the edits are, or why they are not written.
    std::string SaveBesideTheFile();

    UndoRedoService* m_Undo = nullptr;
    const AIECS::AiRegistry* m_Names = nullptr;
    std::shared_ptr<ScribeDocument> m_Document;
    std::string m_OpenError;
    std::filesystem::path m_PendingOpen;
};

} // namespace GameEngine::Editor
