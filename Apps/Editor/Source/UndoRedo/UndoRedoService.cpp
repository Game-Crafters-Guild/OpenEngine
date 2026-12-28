#include "UndoRedo/UndoRedoService.h"

#include "Logger/LogChannel.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <format>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
bool IsGone(const ChangedSinceStep& change)
{
    return change.Content == kMissingAssetFile;
}

// The files of `changes` for which `isMeant` is true, each once.
template <typename Predicate>
std::vector<std::string> NamesOf(const std::vector<ChangedSinceStep>& changes, const Predicate& isMeant)
{
    std::vector<std::string> names;
    for (const ChangedSinceStep& change : changes)
        if (std::string name = "'" + change.Name + "'";
            std::invoke(isMeant, change) && std::ranges::find(names, name) == names.end())
            names.push_back(std::move(name));
    return names;
}

// What `action` would take away: "'A' changed since this step. Undo would take that change away."
std::string DescribeStoppingChanges(const std::vector<ChangedSinceStep>& changes, std::string_view action)
{
    const auto isTextChange = [](const ChangedSinceStep& change) { return !change.IsDeleted && !IsGone(change); };
    std::vector<std::string> sentences;
    if (const std::vector<std::string> names = NamesOf(changes, isTextChange); !names.empty())
        sentences.push_back(std::format("{} changed since this step. {} would take {} away.",
                                        Join(names, ", ", " and "), action,
                                        names.size() == 1 ? "that change" : "those changes"));
    if (const std::vector<std::string> names = NamesOf(changes, &ChangedSinceStep::IsDeleted); !names.empty())
    {
        const char* them = names.size() == 1 ? "it" : "them";
        sentences.push_back(std::format("{} changed since this step made {}. {} would delete {}.",
                                        Join(names, ", ", " and "), them, action, them));
    }
    if (const std::vector<std::string> names = NamesOf(changes, &IsGone); !names.empty())
        sentences.push_back(std::format("{} {} gone. {} would make {} again.", Join(names, ", ", " and "),
                                        names.size() == 1 ? "is" : "are", action, names.size() == 1 ? "it" : "them"));
    return Join(sentences, " ");
}

// What the button that goes past `changes` does, and how to take that back.
std::string DescribeAnyway(const std::vector<ChangedSinceStep>& changes, UndoRedoService::ReplayKind kind)
{
    const bool isOne = changes.size() == 1;
    if (std::ranges::all_of(changes, &IsGone))
        return isOne ? "Makes the file again, with its text of that step."
                     : "Makes the files again, with their texts of that step.";
    const char* change = std::ranges::all_of(changes, &ChangedSinceStep::IsDeleted)
                             ? (isOne ? "Deletes the file." : "Deletes the files.")
                             : (isOne ? "Takes that change away." : "Takes those changes away.");
    const char* them = isOne ? "it" : "them";
    if (kind == UndoRedoService::ReplayKind::Checkout)
        return std::format("{} Go back to the step that is current now to bring {} back.", change, them);
    const char* wayBack = kind == UndoRedoService::ReplayKind::Undo ? "Redo" : "Undo";
    return std::format("{} {} brings {} back.", change, wayBack, them);
}
} // namespace

bool UndoRedoService::ReplayAnyway(const ReplayRefusal& refusal)
{
    if (m_Graph.GetCurrent() == refusal.Start && !HasPendingCommand() && !HasPendingEdit())
        return Checkout(refusal.Destination, {.Changes = refusal.Changes}, refusal.Kind);
    m_Refusal.reset();
    m_LastError = "The history changed since that message, so nothing was undone or redone. Go to the step again.";
    NotifyHistoryChanged();
    return false;
}

void UndoRedoService::EndReplay(bool success, NodeId start, NodeId destination, ReplayKind kind)
{
    if (success)
    {
        ReportSkippedSteps(kind == ReplayKind::Undo   ? "Undo"
                           : kind == ReplayKind::Redo ? "Redo"
                                                      : "The undo history");
        NotifyHistoryChanged();
        return;
    }

    const bool isKept = m_Graph.GetCurrent() == start;
    const char* action = kind == ReplayKind::Undo ? "Undo" : kind == ReplayKind::Redo ? "Redo" : "Going to that step";
    if (!isKept)
        m_LastError = "Could not go to that step: a change could not be written back, and the way back failed too. "
                      "The history is now at the marked step.";
    else if (!m_StoppingReason.empty())
    {
        m_LastError = std::format("{} failed: {} The current step was kept.", action, m_StoppingReason);
        m_Refusal = ReplayRefusal{.Start = start, .Destination = destination, .Kind = kind, .Text = m_LastError};
    }
    else if (m_StoppingChanges.empty() && kind == ReplayKind::Checkout)
        m_LastError = "Could not go to that step: a change could not be written back. The current step was kept.";
    else if (m_StoppingChanges.empty())
        m_LastError = std::format("{} failed: a change could not be written back. The current step was kept.", action);
    else
    {
        m_LastError = DescribeStoppingChanges(m_StoppingChanges, action);
        m_Refusal = ReplayRefusal{.Start = start,
                                  .Destination = destination,
                                  .Kind = kind,
                                  .Changes = m_StoppingChanges,
                                  .Text = m_LastError,
                                  .AnywayLabel = kind == ReplayKind::Undo   ? "Undo Anyway"
                                                 : kind == ReplayKind::Redo ? "Redo Anyway"
                                                                            : "Go Anyway",
                                  .AnywayTooltip = DescribeAnyway(m_StoppingChanges, kind)};
    }
    NotifyHistoryChanged();
    if (m_Refusal)
        m_ReplayRefused.Invoke(ReplayRefusal(*m_Refusal));
}

void UndoRedoService::ReportSkippedSteps(std::string_view verb)
{
    std::vector<std::string> gone;
    std::vector<std::string> changed;
    for (const NodeId id : m_Graph.GetLastSkipped())
    {
        const HistoryGraph::Node* node = m_Graph.Find(id);
        if (!node)
            continue;
        const std::string reason = node->GetSkipReason();
        if (reason.empty())
            gone.push_back("\"" + node->GetTitle() + "\"");
        else
            changed.push_back(std::format("{} skipped {}\"{}\" {}.", verb, node->PassedOver ? "" : "a part of ",
                                          node->GetTitle(), reason));
    }
    if (!gone.empty())
        LOG_WARNING("Undo History: passed over {} {} whose object no longer exists or is not open: {}", gone.size(),
                    gone.size() == 1 ? "step" : "steps", Join(gone, ", "));
    for (const std::string& sentence : changed)
        LOG_WARNING("{}", sentence);
    if (changed.empty() || !m_ShowSkippedStep)
        return;
    m_ShowSkippedStep(changed.size() == 1 ? changed.front()
                                          : std::format("{} The log names {} more skipped steps.", changed.front(),
                                                        changed.size() - 1));
}
} // namespace GameEngine::Editor
