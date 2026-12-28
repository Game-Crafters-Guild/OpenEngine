#pragma once

#include "AIECS/Assets/AiStateTree/AiStateTreeSource.h"
#include "UndoRedo/IEditorCommand.h"

#include <memory>

namespace GameEngine::Editor
{
class ScribeDocument;

/// One edit of a program in the Scribe panel: the whole source before and after it (a program is small).
/// The step is passed over when the document is closed. It is refused when the document read another program from its file
/// since (HistoryReplayScope::Ask).
class ScribeEditCommand final : public IEditorCommand
{
  public:
    ScribeEditCommand(std::weak_ptr<ScribeDocument> document, const char* name, AIECS::AiStateTreeSource before,
                      AIECS::AiStateTreeSource after);

    const char* GetName() const override { return m_Name; }
    const char* GetTypeName() const override { return "ScribeEditCommand"; }
    void Do() override;
    void Undo() override { TryUndo(); }
    void Redo() override { TryRedo(); }
    ReplayResult TryUndo() override { return Replay(m_After, m_Before); }
    ReplayResult TryRedo() override { return Replay(m_Before, m_After); }

  private:
    // `expected` takes the program that the replay replaces, so that the way back brings it back.
    ReplayResult Replay(AIECS::AiStateTreeSource& expected, const AIECS::AiStateTreeSource& shown);

    std::weak_ptr<ScribeDocument> m_Document;
    const char* m_Name = nullptr;
    AIECS::AiStateTreeSource m_Before;
    AIECS::AiStateTreeSource m_After;
};

} // namespace GameEngine::Editor
