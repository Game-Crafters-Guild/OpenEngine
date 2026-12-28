#include "Panels/Scribe/ScribeEditCommand.h"

#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "Panels/Scribe/ScribeDocument.h"
#include "UndoRedo/History/HistoryReplayScope.h"

#include <string>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
std::string TextOf(const AIECS::AiStateTreeSource& source)
{
    std::string text;
    std::string error; // each program of a step was written once before
    AIECS::WriteAiStateTree(source, text, error);
    return text;
}
} // namespace

ScribeEditCommand::ScribeEditCommand(std::weak_ptr<ScribeDocument> document, const char* name,
                                     AIECS::AiStateTreeSource before, AIECS::AiStateTreeSource after)
    : m_Document(std::move(document)), m_Name(name), m_Before(std::move(before)), m_After(std::move(after))
{
}

void ScribeEditCommand::Do()
{
    if (const std::shared_ptr<ScribeDocument> document = m_Document.lock())
        document->ReplaceSource(m_After);
}

ReplayResult ScribeEditCommand::Replay(AIECS::AiStateTreeSource& expected, const AIECS::AiStateTreeSource& shown)
{
    const std::shared_ptr<ScribeDocument> document = m_Document.lock();
    if (!document)
        return ReplayResult::PassedOver;
    // A drag in progress is no part of the history: the step replaces the program from before it.
    const AIECS::AiStateTreeSource& current = document->GetCommittedSource();
    const std::string currentText = TextOf(current);
    const std::string expectedText = TextOf(expected);
    const std::string shownText = TextOf(shown);
    const TextReplayAnswer answer = HistoryReplayScope::Ask({.Step = this,
                                                             .File = document->GetPath(),
                                                             .Current = currentText,
                                                             .Expected = expectedText,
                                                             .Shown = shownText});
    if (answer == TextReplayAnswer::Refuse)
        return ReplayResult::Refused;
    if (answer == TextReplayAnswer::Write)
    {
        expected = current;
        document->ReplaceSource(shown);
    }
    return ReplayResult::Written;
}

} // namespace GameEngine::Editor
