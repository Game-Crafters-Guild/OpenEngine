#pragma once

#include "UndoRedo/History/HistorySnapshotTarget.h"
#include "UndoRedo/IEditorCommand.h"

#include <cstddef>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
/// One revision of a snapshot target: undo writes `before`, redo writes `after`.
class HistorySnapshotCommand final : public IEditorCommand
{
public:
    HistorySnapshotCommand(std::string name, HistorySnapshotTarget target,
                           HistorySnapshotTarget::Snapshot before, HistorySnapshotTarget::Snapshot after)
        : m_Name(std::move(name)), m_Target(std::move(target)), m_Before(std::move(before)), m_After(std::move(after))
    {
        m_Description = m_Target.Describe(m_Before, m_After);
        m_Title = m_Target.Title(m_Before, m_After);
    }

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetDescription() const override { return m_Description; }
    std::string GetTitle() const override { return m_Title.empty() ? m_Name : m_Title; }
    const char* GetTypeName() const override { return "Snapshot"; }
    void Do() override { Redo(); }
    void Undo() override
    {
        if (TryUndo() == ReplayResult::Written)
            NotifyReplay();
    }
    void Redo() override
    {
        if (TryRedo() == ReplayResult::Written)
            NotifyReplay();
    }
    ReplayResult TryUndo() override { return Write(m_After, m_Before); }
    ReplayResult TryRedo() override { return Write(m_Before, m_After); }
    void NotifyReplay() override { m_Target.Notify(EditChangeKind::UndoRedo); }
    std::string GetSkipReason() const override { return m_SkipReason; }
    std::size_t EstimateMemoryBytes() const override { return m_Before.size() + m_After.size(); }
    bool HoldsFileContent() const override { return m_Target.CanChangeOutsideTheEditor(); }

private:
    ReplayResult Write(HistorySnapshotTarget::Snapshot& left, HistorySnapshotTarget::Snapshot& entered)
    {
        m_SkipReason.clear();
        m_Target.Refresh(left, entered);
        return m_Target.Replace(this, left, entered, m_SkipReason);
    }

    std::string m_Name;
    std::string m_Description;
    std::string m_Title;
    std::string m_SkipReason;
    HistorySnapshotTarget m_Target;
    HistorySnapshotTarget::Snapshot m_Before;
    HistorySnapshotTarget::Snapshot m_After;
};
} // namespace GameEngine::Editor
