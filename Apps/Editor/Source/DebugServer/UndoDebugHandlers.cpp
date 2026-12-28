#include "DebugServer/DebugHandlers.h"

#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "UndoRedo/UndoRedoService.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>

namespace GameEngine
{
namespace
{
using json = nlohmann::json;

// One Undo or Redo. `done` and `name` are the names of the reply's fields for the result and for the title of the step.
json ReplayOneStep(Editor::UndoRedoService* history, const json& params, bool isUndo, const char* done, const char* name)
{
    if (!history)
        return Editor::RefuseRequest("The undo history is not available.");
    const std::string title = isUndo ? history->GetNextUndoStep().Title : history->GetNextRedoStep().Title;
    const bool could = isUndo ? history->CanUndo() : history->CanRedo();
    Editor::ReplayConsent consent{.TakesEachChange = params.value("force", false)};
    const bool success = isUndo ? history->Undo(std::move(consent)) : history->Redo(std::move(consent));

    json reply{{done, could && success},
               {name, title},
               {"canUndo", history->CanUndo()},
               {"canRedo", history->CanRedo()},
               {"nextUndo", history->GetNextUndoStep().Title},
               {"nextRedo", history->GetNextRedoStep().Title}};
    if (!could || success)
        return reply;
    reply["reason"] = history->GetLastError();
    json documents = json::array();
    if (const std::optional<Editor::UndoRedoService::ReplayRefusal>& refusal = history->GetRefusal())
        for (const Editor::ChangedSinceStep& change : refusal->Changes)
            documents.push_back(change.Name);
    reply["changedDocuments"] = std::move(documents);
    return reply;
}
} // namespace

void RegisterUndoDebugHandlers(EditorDebugServer& server, const std::unique_ptr<Editor::UndoRedoService>& history)
{
    server.RegisterHandler("undo", [&history](const EditorDebugServer::RequestContext& context) -> json
                           { return ReplayOneStep(history.get(), context.params, true, "undone", "undoneName"); });
    server.RegisterHandler("redo", [&history](const EditorDebugServer::RequestContext& context) -> json
                           { return ReplayOneStep(history.get(), context.params, false, "redone", "redoneName"); });
}

} // namespace GameEngine
