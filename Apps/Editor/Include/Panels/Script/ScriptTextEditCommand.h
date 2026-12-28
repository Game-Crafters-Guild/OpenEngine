#pragma once

#include "Panels/Script/ScriptHistoryDocument.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/IEditorCommand.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
/// One edit of a script: the whole text before and after it. The replay is refused when the script took another text since,
/// such as one from a pull (HistoryReplayScope::Ask).
class ScriptTextEditCommand final : public IEditorCommand
{
public:
    ScriptTextEditCommand(std::shared_ptr<ScriptHistoryDocument> document, std::string before, std::string after)
        : m_Document(std::move(document)), m_Before(std::move(before)), m_After(std::move(after)) {}

    const char* GetName() const override { return "Script Edit"; }
    void Do() override {}
    void Undo() override { TryUndo(); NotifyReplay(); }
    void Redo() override { TryRedo(); NotifyReplay(); }
    ReplayResult TryUndo() override { return Replay(m_After, m_Before); }
    ReplayResult TryRedo() override { return Replay(m_Before, m_After); }
    void NotifyReplay() override { m_Document->Changed().Invoke(); }
    bool IsContinuous() const override { return true; }
    bool IsNoOp() const override { return m_Before == m_After; }

    bool CanMergeWith(const IEditorCommand& other) const override
    {
        const auto* command = dynamic_cast<const ScriptTextEditCommand*>(&other);
        return command && command->m_Document == m_Document && m_After == command->m_Before;
    }
    bool MergeWith(const IEditorCommand& other) override
    {
        if (!CanMergeWith(other))
            return false;
        m_After = static_cast<const ScriptTextEditCommand&>(other).m_After;
        return true;
    }
    std::size_t EstimateMemoryBytes() const override { return m_Before.size() + m_After.size(); }

private:
    // `expected` takes the text that the replay replaces, so that the way back brings it back.
    ReplayResult Replay(std::string& expected, const std::string& shown)
    {
        const TextReplayAnswer answer = HistoryReplayScope::Ask({.Step = this,
                                                                 .File = m_Document->GetPath(),
                                                                 .Current = m_Document->GetText(),
                                                                 .Expected = expected,
                                                                 .Shown = shown});
        if (answer == TextReplayAnswer::Refuse)
            return ReplayResult::Refused;
        if (answer == TextReplayAnswer::Write)
        {
            expected = m_Document->GetText();
            m_Document->SetText(shown);
        }
        return ReplayResult::Written;
    }

    std::shared_ptr<ScriptHistoryDocument> m_Document;
    std::string m_Before;
    std::string m_After;
};
} // namespace GameEngine::Editor
