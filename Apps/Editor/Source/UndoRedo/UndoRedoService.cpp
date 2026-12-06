#include "UndoRedo/UndoRedoService.h"

#include "Logger/LogChannel.h"
#include "Types/StringUtils.h"

#include <string>
#include <vector>

namespace GameEngine::Editor
{
void UndoRedoService::ReportPassedOverSteps() const
{
    const std::vector<NodeId>& passedOver = m_Graph.GetLastPassedOver();
    if (passedOver.empty())
        return;
    std::vector<std::string> titles;
    titles.reserve(passedOver.size());
    for (const NodeId id : passedOver)
        if (const HistoryGraph::Node* node = m_Graph.Find(id))
            titles.push_back("\"" + node->GetTitle() + "\"");
    LOG_WARNING("Undo History: passed over {} {} whose object no longer exists: {}", passedOver.size(),
                passedOver.size() == 1 ? "step" : "steps", Join(titles, ", "));
}
} // namespace GameEngine::Editor
